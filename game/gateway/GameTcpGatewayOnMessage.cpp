/**
 * @file GameTcpGatewayOnMessage.cpp
 * @brief Gateway 入站帧：一次读事件拆成多帧，再按固定顺序分流。
 *
 * 读路径在这条连接的 EventLoop 上：
 *   Channel 可读 → TcpConnection::HandleMessage → GameTcpGateway::OnMessage。
 *
 * OnMessage 只做四件事：记耗时、按回包队列暂停/恢复读、拆帧、逐帧调用 DispatchOneFrame。
 * 一帧的关卡顺序写在 DispatchOneFrame 里。Hello / 心跳在 Gateway 上直接应答；
 * Login / Register / Reconnect / Logout 由本机编排，不转发给 GameLogic；
 * 已绑定的地图命令走 EnterMap 等编排；其余放行的业务帧交给 GameRequestTransport。
 */

#include "GameTcpGateway.h"
#include "GameTcpGatewayInternal.h"

#include "AoiEvidence.h"
#include "BotLoginWave.h"
#include "AoiMoveCoalesceLedger.h"
#include "AoiOutboundOrder.h"
#include "AoiStrip.h"
#include "InboundFrameBatch.h"
#include "MoveSendConfig.h"
#include "SendBufV2.h"
#include "SlowClientPolicy.h"
#include "AoiPublishQueue.h"
#include "Buffer.h"
#include "RecentSamples.h"
#include "ServerStats.h"
#include "CommandPolicy.h"
#include "ControlResponseOutbox.h"
#include "EventLoop.h"
#include "FormalMode.h"
#include "GameRequestPlayerId.h"
#include "GameRequestTransport.h"
#include "GatewayAuthFlow.h"
#include "GatewayAuthPolicy.h"
#include "GatewayConnGuard.h"
#include "GatewayConnRegistry.h"
#include "GatewayDisconnectAsync.h"
#include "GatewayIdentity.h"
#include "GatewayLoginRoute.h"
#include "HealthProbe.h"
#include "InProcessTransport.h"
#include "Logging.h"
#include "PacketTiming.h"
#include "LoginAdmission.h"
#include "MapCatalog.h"
#include "OpsMetrics.h"
#include "PlayerSerialQueue.h"
#include "ProtocolHandshake.h"
#include "ProtoFraming.h"
#include "PublicError.h"
#include "ReliableOutbox.h"
#include "ReplySink.h"
#include "ReplyStage.h"

#include <sys/ioctl.h>
#include "RpcOffloadPool.h"
#include "SceneKind.h"
#include "ServiceHealth.h"
#include "SessionHandle.h"
#include "TcpConnection.h"
#include "TcpReplySink.h"
#include "TcpServer.h"
#include "game.pb.h"
#include <atomic>
#include <bthread/countdown_event.h>
#include <butil/time.h>

#include "PushReplayStore.h"
#include "SessionStore.h"
#include "GatewayAuthClients.h"
#include "GatewayEnterMapOrchestrator.h"
#include "GatewayLoginOrchestrator.h"
#include "GatewayLogoutPolicy.h"
#include "SessionRpcClient.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace game_tcp_gateway_internal;

namespace {

// ---------------------------------------------------------------------------
// 分类。只给指标和日志用，不决定能不能转发。
// ---------------------------------------------------------------------------

// 一帧里可能有多个 body。这里按握手、会话、地图、移动的优先级取一个名字。
const char *ClassifyPktKind(const game::GameRequest &peek) {
    if (peek.has_client_hello())
        return "hello";
    if (peek.has_heartbeat())
        return "heartbeat";
    if (peek.has_reconnect())
        return "reconnect";
    if (peek.has_login())
        return "login";
    if (peek.has_register_())
        return "register";
    if (peek.has_enter_map())
        return "enter_map";
    if (peek.has_query_map_lines())
        return "query_lines";
    if (peek.has_move())
        return "move";
    if (peek.has_world_snapshot())
        return "snapshot";
    if (peek.has_friend_list())
        return "friend";
    if (peek.has_push_ack())
        return "push_ack";
    return "other";
}

// ---------------------------------------------------------------------------
// 读背压。回包堆在控制队列里时先停读，避免一边读一边把发送缓冲撑满。
// ---------------------------------------------------------------------------

// 高水位关掉 EPOLLIN。降到低水位，或者暂停已超过 ReadPauseMaxMs，再打开。
// 暂停期间的时间记入空闲额度，避免客户端因为我们停读而被空闲超时关掉。
void ApplyReadBackpressure(const std::shared_ptr<TcpConnection> &conn) {
    if (!ReadBackpressureEnabled())
        return;
    const size_t depth = ControlResponseOutbox::Instance().Depth(conn->id());
    const size_t bytes = ControlResponseOutbox::Instance().QueuedBytes(conn->id());
    const bool high = ReplyQueueHigh(depth, bytes);
    const bool low = ReplyQueueLow(depth, bytes);
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    if (conn->read_paused() && (low || conn->ReadPauseAgeMs(now) >= ReadPauseMaxMs())) {
        const int64_t credit = conn->EndReadPause(now);
        GatewayConnGuard::Instance().AddIdleCredit(conn->id(), credit);
    } else if (!conn->read_paused() && high) {
        conn->SetReadEnabled(false);
    }
}

// ---------------------------------------------------------------------------
// 握手。这两类帧在 Gateway 上应答，不进登录编排，也不转发 GameLogic。
// ---------------------------------------------------------------------------

// 校验协议版本、schema、客户端版本，再附上当前地图清单。
// 成功才把这条连接标成 HelloOk。正式环境里，Login/Register/Reconnect/心跳都要等这个标记。
// 地图清单在校验之后覆盖写回：失败的 Hello 也带上地图，方便客户端提示升级或换图。
void HandleClientHelloFrame(const std::shared_ptr<TcpConnection> &conn,
                            const std::shared_ptr<ReplySink> &tcp_sink,
                            const game::GameRequest &peek) {
    game::GameResponse outer;
    outer.set_seq(peek.seq());
    game::ServerHelloRsp hello;
    gameproto::HandleClientHello(peek.client_hello(), conn->id(), &hello, &outer);
    hello.set_gameplay_config_version(MapCatalog::Instance().gameplay_config_version());
    hello.set_map_manifest_version(MapCatalog::Instance().map_manifest_version());
    hello.clear_maps();
    for (const auto &ent : MapCatalog::Instance().ManifestEntries()) {
        auto *m = hello.add_maps();
        m->set_map_template_id(ent.map_template_id);
        m->set_data_version(ent.data_version);
        m->set_sha256(ent.sha256);
        m->set_scene_name(ent.scene_name);
        m->set_kind(SceneKindToString(ent.policy.kind));
        if (ent.visual_map_template_id != 0)
            m->set_visual_map_template_id(ent.visual_map_template_id);
        for (const auto &p : ent.portals) {
            auto *pp = m->add_portals();
            pp->set_portal_id(p.portal_id);
            pp->set_from_map_template_id(p.from_map_template_id);
            pp->set_to_map_template_id(p.to_map_template_id);
            pp->mutable_position()->set_x(p.position.x);
            pp->mutable_position()->set_y(p.position.y);
            pp->mutable_position()->set_z(p.position.z);
            pp->set_yaw(p.yaw);
            pp->set_trigger_radius(p.trigger_radius);
        }
    }
    *outer.mutable_server_hello() = hello;
    if (hello.ok()) {
        GatewayConnGuard::Instance().SetHelloOk(conn->id(), true);
        IOpsMetrics &ops_28 = OpsMetrics::Instance();
        ops_28.IncHelloOk();
        static std::atomic<uint32_t> hello_logs{0};
        if ((hello_logs.fetch_add(1, std::memory_order_relaxed) & 31) == 0) {
            LOG_INFO << "ClientHello ok conn#" << conn->id()
                     << " platform=" << peek.client_hello().platform()
                     << " client_version=" << peek.client_hello().client_version()
                     << " maps=" << hello.maps_size()
                     << " manifest_ver=" << hello.map_manifest_version();
        }
    } else {
        GatewayConnGuard::Instance().SetHelloOk(conn->id(), false);
        IOpsMetrics &ops_27 = OpsMetrics::Instance();
        ops_27.IncHelloFail();
        LOG_WARN << "ClientHello fail conn#" << conn->id() << " code=" << hello.error_code();
    }
    std::string body, out;
    if (outer.SerializeToString(&body) && gameproto::EncodeFrame(body, &out))
        tcp_sink->SendFrame(out);
}

// 心跳不进业务队列。写不进发送缓冲时 SubmitControlOnLoop 放进有序控制队列，连接保持打开。
// 返回值：>0 已经写进缓冲，0 在队列里等，<0 帧没编出来或连接已关。
void HandleHeartbeatFrame(const std::shared_ptr<TcpConnection> &conn,
                          const std::shared_ptr<ReplySink> &tcp_sink, const game::GameRequest &peek,
                          bool bound, std::chrono::steady_clock::time_point handler_t0) {
    AoiNoteHeartbeatRequest();
    if (ClientHelloRequired() && !GatewayConnGuard::Instance().HelloOk(conn->id())) {
        SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrUnauthenticated,
                      "hello required");
        return;
    }
    const std::string hb_lim = GatewayConnGuard::Instance().CheckHeartbeatRate(conn->id(), bound);
    if (!hb_lim.empty()) {
        IOpsMetrics &ops_26 = OpsMetrics::Instance();
        ops_26.IncHeartbeatLimited();
        SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrRateLimited,
                      "heartbeat rate limited");
        return;
    }
    game::GameResponse outer;
    outer.set_seq(peek.seq());
    outer.set_ok(true);
    auto *hb = outer.mutable_heartbeat();
    hb->set_ok(true);
    hb->set_error_code(gameproto::kErrOk);
    hb->set_server_time_ms(gameproto::PublicNowMs());
    hb->set_echo_ms(peek.heartbeat().echo_ms());
    hb->set_server_recv_ms(gameproto::PublicNowMs());
    hb->set_jitter_hint_ms(gameproto::HeartbeatIntervalMs() / 5);
    gameproto::PromotePublicError(&outer, conn->id());
    std::string body, out;
    // 心跳在本连接 EventLoop 上直接写。写不进缓冲就进有序队列，不关连接也不丢应答。
    int hb_rc = -1;
    if (outer.SerializeToString(&body) && gameproto::EncodeFrame(body, &out)) {
        ReplyStage::Inc("heartbeat", ReplyStage::GatewayCallbackReceived);
        ReplyStage::Inc("heartbeat", ReplyStage::LogicResponseReady);
        ReplyStage::Inc("heartbeat", ReplyStage::EventLoopEnqueued);
        IOpsMetrics &ops_25 = OpsMetrics::Instance();
        ops_25.IncReplyGenerated();
        hb_rc = SubmitControlOnLoop(conn, peek.seq(), "heartbeat", out);
    } else {
        ReplyStage::Inc("heartbeat", ReplyStage::ConnectionClosedBeforeReply);
    }
    const auto hb_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - handler_t0)
                           .count();
    if (hb_ms >= 500) {
        IOpsMetrics &ops_24 = OpsMetrics::Instance();
        ops_24.IncSlowReply("heartbeat");
        LOG_WARN << "slow heartbeat conn#" << conn->id() << " ms=" << hb_ms
                 << " wrote=" << (hb_rc > 0 ? 1 : 0) << " queued=" << (hb_rc == 0 ? 1 : 0)
                 << " send_buf=" << (conn->send_buf() ? conn->send_buf()->readablebytes() : 0)
                 << " unsent=" << conn->unsent_bytes()
                 << " loop_todo=" << (conn->loop() ? conn->loop()->TodoDepth() : 0);
    }
}

using BoundMapBeginFn = std::function<bool(const SessionHandle &, const std::string &,
                                           std::function<void(bool, std::string, SessionHandle)>)>;

// ---------------------------------------------------------------------------
// 已绑定之后的地图命令。排队失败也在这里回 Overloaded，调用方不再转发。
// ---------------------------------------------------------------------------

// reject_if_draining：摘流时拒绝进图、切线和传送门，避免把人送进正在下线的 Gateway。
// apply_route_on_ok：编排成功后把粘性 gamelogic / 地图 / epoch / route_version 写回连接表。
// 返回 true 表示这帧已经由地图编排接管（含拒绝）。
bool BeginBoundMapOrchestration(const std::shared_ptr<TcpConnection> &conn,
                                const std::shared_ptr<ReplySink> &tcp_sink,
                                const SessionHandle &handle, const std::string &payload,
                                uint64_t req_seq, const char *pkt_kind, bool reject_if_draining,
                                bool apply_route_on_ok, const BoundMapBeginFn &begin_fn) {
    if (reject_if_draining && ServiceHealth::Instance().draining()) {
        IOpsMetrics &ops_23 = OpsMetrics::Instance();
        ops_23.IncDrainReject();
        SendPublicErr(tcp_sink, conn->id(), req_seq, gameproto::kErrOverloaded, "gateway draining");
        return true;  // handled
    }
    const uint64_t conn_id = conn->id();
    auto sink = tcp_sink;
    SessionHandle h = handle;
    ReplyStage::Inc(pkt_kind, ReplyStage::LogicDispatchStarted);
    const bool started =
        begin_fn(h, payload,
                 [conn_id, sink, apply_route_on_ok](bool ok, std::string out, SessionHandle route) {
                     if (apply_route_on_ok && ok) {
                         GatewayConnRegistry::Instance().ApplyRoute(
                             conn_id, route.gamelogic_instance_id, route.map_instance_id,
                             route.owner_epoch, route.route_version);
                     }
                     (void)ok;
                     if (!out.empty() && sink)
                         sink->SendFrame(out);
                 });
    if (!started) {
        IOpsMetrics &ops_22 = OpsMetrics::Instance();
        ops_22.IncQueueOverload();
        SendPublicErr(tcp_sink, conn->id(), req_seq, gameproto::kErrOverloaded, "queue overloaded");
    }
    return true;
}

// ---------------------------------------------------------------------------
// 推送确认。只接受当前绑定的 session / fence / generation，旧 Session 的 ACK 不能裁新回放。
// ---------------------------------------------------------------------------

// 返回 false 表示这帧不是 PushAck，调用方继续往下走。是 PushAck 时无论成功失败都返回 true。
bool HandlePushAckFrame(const std::shared_ptr<TcpConnection> &conn,
                        const std::shared_ptr<ReplySink> &tcp_sink,
                        const GatewayConnRegistry::Bind &sticky, const std::string &frame,
                        std::chrono::steady_clock::time_point handler_t0) {
    game::GameRequest peek;
    if (!peek.ParseFromString(frame) || !peek.has_push_ack())
        return false;
    game::GameResponse rsp;
    rsp.set_seq(peek.seq());
    auto *ack = rsp.mutable_push_ack();
    const uint64_t pid = sticky.player_id != 0 ? sticky.player_id : peek.push_ack().player_id();
    const uint64_t aseq = peek.push_ack().ack_server_seq();
    const std::string ack_sid =
        peek.push_ack().session_id().empty() ? sticky.session_id : peek.push_ack().session_id();
    const std::string ack_fence =
        peek.push_ack().fence_token().empty() ? sticky.token : peek.push_ack().fence_token();
    const uint64_t ack_gen =
        peek.push_ack().generation() != 0 ? peek.push_ack().generation() : sticky.generation;
    bool ok_ack = false;
    std::string ack_msg = "ack rejected";
    uint64_t trimmed = 0;
    // 仅当前 session/fence/generation 可裁剪；旧 Session ACK 不得影响新 Session
    if (pid == sticky.player_id && aseq > 0 && ack_sid == sticky.session_id &&
        (ack_fence.empty() || ack_fence == sticky.token) &&
        (ack_gen == 0 || ack_gen == sticky.generation)) {
        if (PushReplayStore::Instance().Available()) {
            auto ar = PushReplayStore::Instance().Ack(pid, ack_sid, aseq);
            ok_ack = ar.ok();
            trimmed = ar.trimmed_to_seq;
            if (ar.status == PushReplayStore::AckStatus::Ok) {
                IOpsMetrics &ops_21 = OpsMetrics::Instance();
                ops_21.IncPushAckOk();
                ack_msg = "acked";
            } else if (ar.status == PushReplayStore::AckStatus::Duplicate) {
                IOpsMetrics &ops_20 = OpsMetrics::Instance();
                ops_20.IncPushAckDuplicate();
                ack_msg = "acked";
            } else if (ar.status == PushReplayStore::AckStatus::Ahead) {
                IOpsMetrics &ops_19 = OpsMetrics::Instance();
                ops_19.IncPushAckAheadRejected();
                ack_msg = ar.error_code.empty() ? "ERR_ACK_AHEAD" : ar.error_code;
            } else if (ar.status == PushReplayStore::AckStatus::Stale) {
                IOpsMetrics &ops_18 = OpsMetrics::Instance();
                ops_18.IncPushAckStaleRejected();
                ack_msg = gameproto::kErrAoiResyncRequired;
            } else if (ar.status == PushReplayStore::AckStatus::Gap) {
                IOpsMetrics &ops_17 = OpsMetrics::Instance();
                ops_17.IncPushAckGap();
                ack_msg = gameproto::kErrAoiResyncRequired;
            } else {
                ack_msg = ar.error_code.empty() ? "ack rejected" : ar.error_code;
            }
        } else {
            ack_msg = "ERR_ACK_UNAVAILABLE";
        }
    } else {
        IOpsMetrics &ops_16 = OpsMetrics::Instance();
        ops_16.IncPushAckStaleRejected();
        ack_msg = "ERR_ACK_STALE";
    }
    ack->set_ok(ok_ack);
    ack->set_message(ack_msg);
    ack->set_trimmed_to_seq(ok_ack ? trimmed : 0);
    rsp.set_ok(ok_ack);
    rsp.set_message(ack->message());
    gameproto::PromotePublicError(&rsp, conn->id());
    std::string body, out;
    int ack_rc = -1;
    if (rsp.SerializeToString(&body) && gameproto::EncodeFrame(body, &out)) {
        ReplyStage::Inc("push_ack", ReplyStage::GatewayCallbackReceived);
        ReplyStage::Inc("push_ack", ReplyStage::LogicResponseReady);
        ReplyStage::Inc("push_ack", ReplyStage::EventLoopEnqueued);
        IOpsMetrics &ops_15 = OpsMetrics::Instance();
        ops_15.IncReplyGenerated();
        ack_rc = SubmitControlOnLoop(conn, peek.seq(), "push_ack", out);
    } else {
        ReplyStage::Inc("push_ack", ReplyStage::ConnectionClosedBeforeReply);
    }
    const auto ack_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - handler_t0)
                            .count();
    if (ack_ms >= 500) {
        IOpsMetrics &ops_14 = OpsMetrics::Instance();
        ops_14.IncSlowReply("push_ack");
        LOG_WARN << "slow push_ack conn#" << conn->id() << " ms=" << ack_ms
                 << " wrote=" << (ack_rc > 0 ? 1 : 0) << " queued=" << (ack_rc == 0 ? 1 : 0)
                 << " send_buf=" << (conn->send_buf() ? conn->send_buf()->readablebytes() : 0)
                 << " unsent=" << conn->unsent_bytes()
                 << " loop_todo=" << (conn->loop() ? conn->loop()->TodoDepth() : 0);
    }
    return true;
}

// ---------------------------------------------------------------------------
// 登录、注册、重连、登出。这些帧由 Gateway 编排：Auth → Session → BindPlayer。
// 不把密码或会话帧转发给 GameLogic。
// ---------------------------------------------------------------------------

enum class GatewayAuthKind { Login, Register, Reconnect, Logout };

// Login/Reconnect 先占 LoginAdmission，再占这条连接上的 AuthFlow。Register/Logout 不占槽。
// 返回 false 表示已经回了 Overloaded，调用方不要再往下投递。
bool TryHoldLoginAdmissionAndAuthFlow(const std::shared_ptr<ReplySink> &sink, uint64_t conn_id,
                                      uint64_t seq, bool needs_flow, bool is_reconnect,
                                      uint64_t *flow_gen) {
    if (!needs_flow)
        return true;
    if (!LoginAdmission::Instance().TryAcquire(is_reconnect)) {
        SendPublicErr(sink, conn_id, seq, gameproto::kErrOverloaded, "login admission");
        return false;
    }
    if (!GatewayAuthFlow::Instance().TryBegin(conn_id, flow_gen)) {
        LoginAdmission::Instance().Release();
        SendPublicErr(sink, conn_id, seq, gameproto::kErrOverloaded, "auth flow in progress");
        return false;
    }
    return true;
}

void ReleaseLoginAdmissionAndAuthFlow(bool needs_flow, uint64_t conn_id, uint64_t flow_gen) {
    if (!needs_flow)
        return;
    GatewayAuthFlow::Instance().End(conn_id, flow_gen);
    LoginAdmission::Instance().Release();
}

// flow_gen 对不上这一轮：补偿 Session，清空回包，不再 Bind。Login 与 Reconnect 共用。
// 返回 true 表示已经 RememberBind。
bool MaybeRememberBindOrCompensate(GatewayAuthKind kind, const std::shared_ptr<ReplySink> &sink,
                                   uint64_t conn_id, uint64_t flow_gen,
                                   gameproto::GatewayLoginRoute &route, std::string *out) {
    if (GatewayAuthFlow::Instance().AcceptCallback(conn_id, flow_gen)) {
        RememberBind(conn_id, route.player_id, route.fence_token, route.session_id,
                     route.generation, sink, &route);
        return true;
    }
    gameproto::CompensateGatewaySession(route.player_id, route.session_id, route.fence_token,
                                        route.generation);
    if (kind == GatewayAuthKind::Login) {
        LOG_WARN << "login bind skipped (stale flow/conn) player=" << route.player_id
                 << " conn=" << conn_id;
    } else {
        LOG_WARN << "reconnect bind skipped (stale flow/conn) player=" << route.player_id
                 << " conn=" << conn_id;
    }
    out->clear();
    return false;
}

// 只在绑定成功且连接还活着时调用。先把登录回包写出去并清空 out，再冲可靠补发。
// 长度前缀合法就当已经编码的帧，否则再 EncodeFrame。
void FlushPendingReconnectPushes(const std::shared_ptr<ReplySink> &sink, uint64_t conn_id,
                                 const gameproto::GatewayLoginRoute &route, std::string *out) {
    if (out->empty() || !sink || !GatewayAuthFlow::Instance().Alive(conn_id))
        return;
    sink->SendFrame(*out);
    out->clear();
    for (const std::string &pl : route.pending_push_payloads) {
        std::string frame;
        if (pl.size() >= 4) {
            const uint32_t be = (static_cast<uint8_t>(pl[0]) << 24) |
                                (static_cast<uint8_t>(pl[1]) << 16) |
                                (static_cast<uint8_t>(pl[2]) << 8) | static_cast<uint8_t>(pl[3]);
            if (be + 4 == pl.size())
                frame = pl;
        }
        if (frame.empty() && !gameproto::EncodeFrame(pl, &frame))
            continue;
        GatewayConnRegistry::Instance().SendBySession(route.session_id, frame);
    }
}

// Login 成功只在释放槽位之后统一发送。Reconnect 成功且连接仍活着时，在这里先发回包再补推送，
// out 被清空，末尾那次发送因此跳过。过期 flow 不绑定也不发送。
void FinishGatewayAuth(GatewayAuthKind kind, bool ok, std::string out,
                       gameproto::GatewayLoginRoute route, const std::shared_ptr<ReplySink> &sink,
                       uint64_t conn_id, uint64_t flow_gen, bool needs_flow) {
    if (kind == GatewayAuthKind::Login) {
        IOpsMetrics &ops_12 = OpsMetrics::Instance();
        IOpsMetrics &ops_11 = OpsMetrics::Instance();
        if (ok)
            ops_12.IncLoginOk();
        else
            ops_11.IncLoginFail();
        if (ok && route.player_id != 0)
            MaybeRememberBindOrCompensate(kind, sink, conn_id, flow_gen, route, &out);
    } else if (kind == GatewayAuthKind::Register) {
        IOpsMetrics &ops_10 = OpsMetrics::Instance();
        IOpsMetrics &ops_9 = OpsMetrics::Instance();
        if (ok)
            ops_10.IncRegisterOk();
        else
            ops_9.IncRegisterFail();
    } else if (kind == GatewayAuthKind::Reconnect) {
        IOpsMetrics &ops_8 = OpsMetrics::Instance();
        IOpsMetrics &ops_7 = OpsMetrics::Instance();
        if (ok)
            ops_8.IncReconnectOk();
        else
            ops_7.IncReconnectFail();
        if (ok && route.player_id != 0 &&
            MaybeRememberBindOrCompensate(kind, sink, conn_id, flow_gen, route, &out))
            FlushPendingReconnectPushes(sink, conn_id, route, &out);
    }
    ReleaseLoginAdmissionAndAuthFlow(needs_flow, conn_id, flow_gen);
    if (!out.empty() && sink && (!needs_flow || GatewayAuthFlow::Instance().Alive(conn_id)))
        sink->SendFrame(out);
}

// 同一玩家串行执行。这条连接已经权威下线时不再打 Session，直接回 already offline。
void PostGatewayLogout(const std::string &gw, uint64_t conn_id, const std::string &payload,
                       const std::shared_ptr<ReplySink> &sink) {
    std::string out;
    gameproto::GatewayLogoutResult lr;
    if (HasAuthoritativeLogout(conn_id)) {
        game::GameRequest req;
        game::GameResponse rsp;
        if (req.ParseFromString(payload))
            rsp.set_seq(req.seq());
        rsp.set_ok(true);
        rsp.set_error_code("OK");
        rsp.set_message("already offline");
        game::LogoutRsp *body = rsp.mutable_logout();
        body->set_ok(true);
        body->set_message("already offline");
        std::string b;
        if (rsp.SerializeToString(&b))
            gameproto::EncodeFrame(b, &out);
        lr.encoded = !out.empty();
        lr.session_ok = true;
        lr.logic_ok = true;
    } else {
        (void)gameproto::OrchestrateGatewayLogout(gw, conn_id, payload, &out, &lr);
        if (lr.clear_bind)
            MarkAuthoritativeLogout(conn_id);
    }
    if (!out.empty() && sink)
        sink->SendFrame(out);
}

// 摘流时只拒绝新的 Login/Register；Reconnect/Logout 继续，方便把人迁走或下线。
// 回调回来时用 flow_gen 确认还是这一轮。队列没投递出去时，占过的槽在这里释放。
bool HandleGatewayAuthPayload(const std::shared_ptr<TcpConnection> &conn,
                              const std::shared_ptr<ReplySink> &tcp_sink, bool bound,
                              const GatewayConnRegistry::Bind &sticky, const std::string &frame,
                              const char *pkt_kind) {
    game::GameRequest peek;
    peek.ParseFromString(frame);
    // 摘流：拒绝新 Login/Register；Reconnect/Logout 仍放行以便迁移
    if (ServiceHealth::Instance().draining() && (peek.has_login() || peek.has_register_())) {
        IOpsMetrics &ops_13 = OpsMetrics::Instance();
        ops_13.IncDrainReject();
        SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrOverloaded,
                      "gateway draining");
        return true;
    }
    const std::string auth_lim = GatewayConnGuard::Instance().CheckAuthCommandRate(conn->id());
    if (!auth_lim.empty() && (peek.has_login() || peek.has_register_())) {
        SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrRateLimited,
                      "auth rate limited");
        return true;
    }
    const uint64_t shard_key = bound                  ? sticky.player_id
                               : peek.has_login()     ? peek.login().player_id()
                               : peek.has_reconnect() ? peek.reconnect().player_id()
                               : peek.has_logout()    ? peek.logout().player_id()
                                                      : conn->id();
    const uint64_t conn_id = conn->id();
    const std::string gw = g_gateway_id;
    std::shared_ptr<ReplySink> sink = tcp_sink;
    const std::string payload = frame;

    uint64_t flow_gen = 0;
    const bool needs_flow = peek.has_login() || peek.has_reconnect();
    if (!TryHoldLoginAdmissionAndAuthFlow(tcp_sink, conn_id, peek.seq(), needs_flow,
                                          peek.has_reconnect(), &flow_gen))
        return true;

    bool started = false;
    ReplyStage::Inc(pkt_kind, ReplyStage::LogicDispatchStarted);
    if (peek.has_login()) {
        started = gameproto::BeginOrchestrateGatewayLogin(
            gw, conn_id, payload, shard_key,
            [sink, conn_id, flow_gen, needs_flow](bool ok, std::string out,
                                                  gameproto::GatewayLoginRoute route) {
                FinishGatewayAuth(GatewayAuthKind::Login, ok, std::move(out), std::move(route),
                                  sink, conn_id, flow_gen, needs_flow);
            });
    } else if (peek.has_register_()) {
        started = gameproto::BeginOrchestrateGatewayRegister(
            payload, shard_key,
            [sink, conn_id, flow_gen, needs_flow](bool ok, std::string out,
                                                  gameproto::GatewayLoginRoute route) {
                FinishGatewayAuth(GatewayAuthKind::Register, ok, std::move(out), std::move(route),
                                  sink, conn_id, flow_gen, needs_flow);
            });
    } else if (peek.has_reconnect()) {
        started = gameproto::BeginOrchestrateGatewayReconnect(
            gw, conn_id, payload, shard_key,
            [sink, conn_id, flow_gen, needs_flow](bool ok, std::string out,
                                                  gameproto::GatewayLoginRoute route) {
                FinishGatewayAuth(GatewayAuthKind::Reconnect, ok, std::move(out), std::move(route),
                                  sink, conn_id, flow_gen, needs_flow);
            });
    } else {
        started = PlayerSerialQueue::Instance().TryPost(shard_key, [gw, conn_id, payload, sink]() {
            PostGatewayLogout(gw, conn_id, payload, sink);
        });
    }
    if (!started) {
        ReleaseLoginAdmissionAndAuthFlow(needs_flow, conn_id, flow_gen);
        IOpsMetrics &ops_6 = OpsMetrics::Instance();
        ops_6.IncQueueOverload();
        SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrOverloaded,
                      "queue overloaded");
    }
    return true;
}

// 已绑定连接上的地图命令。没对上这些 body 时返回 false，调用方再转发给 GameLogic。
// 进图、切线、传送门在 Gateway 摘流时直接拒绝，并在成功后更新粘性路由。
// 排队、建副本、查分线不因摘流拒绝，也不改粘性路由。
bool TryHandleBoundMapCommands(const std::shared_ptr<TcpConnection> &conn,
                               const std::shared_ptr<ReplySink> &tcp_sink,
                               const SessionHandle &handle, const game::GameRequest &peek,
                               const std::string &frame, const char *pkt_kind) {
    const uint64_t seq = peek.seq();
    if (peek.has_enqueue_map()) {
        return BeginBoundMapOrchestration(
            conn, tcp_sink, handle, frame, seq, pkt_kind, false, false,
            [](const SessionHandle &h, const std::string &payload,
               std::function<void(bool, std::string, SessionHandle)> cb) {
                return gameproto::BeginOrchestrateGatewayEnqueueMap(h, payload, std::move(cb));
            });
    }
    if (peek.has_switch_line()) {
        return BeginBoundMapOrchestration(
            conn, tcp_sink, handle, frame, seq, pkt_kind, true, true,
            [](const SessionHandle &h, const std::string &payload,
               std::function<void(bool, std::string, SessionHandle)> cb) {
                return gameproto::BeginOrchestrateGatewaySwitchLine(h, payload, std::move(cb));
            });
    }
    if (peek.has_create_dungeon()) {
        return BeginBoundMapOrchestration(
            conn, tcp_sink, handle, frame, seq, pkt_kind, false, false,
            [](const SessionHandle &h, const std::string &payload,
               std::function<void(bool, std::string, SessionHandle)> cb) {
                return gameproto::BeginOrchestrateGatewayCreateDungeon(h, payload, std::move(cb));
            });
    }
    if (peek.has_interact_portal()) {
        return BeginBoundMapOrchestration(
            conn, tcp_sink, handle, frame, seq, pkt_kind, true, true,
            [](const SessionHandle &h, const std::string &payload,
               std::function<void(bool, std::string, SessionHandle)> cb) {
                return gameproto::BeginOrchestrateGatewayInteractPortal(h, payload, std::move(cb));
            });
    }
    if (peek.has_query_map_lines()) {
        return BeginBoundMapOrchestration(
            conn, tcp_sink, handle, frame, seq, pkt_kind, false, false,
            [](const SessionHandle &h, const std::string &payload,
               std::function<void(bool, std::string, SessionHandle)> cb) {
                return gameproto::BeginOrchestrateGatewayQueryMapLines(h, payload, std::move(cb));
            });
    }
    if (peek.has_enter_map()) {
        return BeginBoundMapOrchestration(
            conn, tcp_sink, handle, frame, seq, pkt_kind, true, true,
            [](const SessionHandle &h, const std::string &payload,
               std::function<void(bool, std::string, SessionHandle)> cb) {
                return gameproto::BeginOrchestrateGatewayEnterMap(h, payload, std::move(cb));
            });
    }
    return false;
}

// rank 小的先处理。相等时 stable_sort 保留读到的先后。
bool InboundFrameEarlier(const InboundFrame &a, const InboundFrame &b) { return a.rank < b.rank; }

// ---------------------------------------------------------------------------
// 拆帧。坏长度或读缓冲超过上限时已经 HandleClose，调用方不要再处理本轮。
// ---------------------------------------------------------------------------

// DecodeInboundFrames 最多扫 256 个完整帧；半包留在 read_buf。
// 排序键：0 = Hello/心跳，1 = 登录类，2 = 其它。stable_sort 保证同一档仍按到达顺序。
// 本轮真正分发的帧数是 FramesPerWake（默认 64）。多出来的完整帧重新编码，
// 放回缓冲最前面，排在还没凑齐的半包之前，下一轮先处理它们。
bool DecodeAndCapInboundFrames(const std::shared_ptr<TcpConnection> &conn, Buffer *rb,
                               std::vector<InboundFrame> *frames, size_t *out_frame_count) {
    const size_t nread = static_cast<size_t>(rb->readablebytes());
    IOpsMetrics &ops_5 = OpsMetrics::Instance();
    ops_5.AddGatewayRxBytes(nread);

    const std::string raw = rb->PeekAllAsString();
    size_t offset = 0;
    size_t parses = 0;
    constexpr size_t kScanCap = 256;
    if (!DecodeInboundFrames(raw, kScanCap, frames, &offset, &parses)) {
        IOpsMetrics &ops_4 = OpsMetrics::Instance();
        ops_4.IncIllegalFrame();
        LOG_WARN << "GameTcpGateway invalid frame conn#" << conn->id()
                 << " stream_bytes=" << raw.size();
        rb->RetrieveAll();
        conn->HandleClose();
        return false;
    }
    (void)parses;
    IOpsMetrics &ops_3 = OpsMetrics::Instance();
    for (size_t i = 0; i < frames->size(); ++i)
        ops_3.AddGatewayRxFrames(1);
    if (offset > 0)
        rb->Retrieve(static_cast<int>(offset));
    if (frames->size() > 1)
        std::stable_sort(frames->begin(), frames->end(), InboundFrameEarlier);
    if (static_cast<size_t>(rb->readablebytes()) > conn->max_read_buf_bytes()) {
        LOG_WARN << "GameTcpGateway stream overflow conn#" << conn->id();
        rb->RetrieveAll();
        conn->HandleClose();
        return false;
    }
    const size_t kMaxFramesPerWake = static_cast<size_t>(FramesPerWake());
    *out_frame_count = frames->size();
    if (frames->size() > kMaxFramesPerWake) {
        std::string putback;
        for (size_t i = kMaxFramesPerWake; i < frames->size(); ++i) {
            std::string encoded;
            if (gameproto::EncodeFrame((*frames)[i].payload, &encoded))
                putback.append(encoded);
        }
        if (!putback.empty()) {
            // offset 已消费完整帧后，缓冲可能为空（无半包尾巴）；空缓冲不得当作错误。
            std::string tail;
            if (rb->readablebytes() > 0)
                tail = rb->RetrieveAllAsString();
            rb->Append(putback);
            if (!tail.empty())
                rb->Append(tail);
        }
        frames->resize(kMaxFramesPerWake);
    }
    return true;
}

// 函数结束时记下这一帧在 Gateway 上花了多久。慢帧和抽样帧同时记下发送缓冲。
struct HandlerSpan {
    const char *kind = "other";
    uint64_t conn_id = 0;
    uint64_t player = 0;
    uint64_t seq = 0;
    TcpConnection *live = nullptr;
    bool sample = false;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    ~HandlerSpan() {
        if (!live)
            return;
        const std::chrono::milliseconds::rep ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0)
                .count();
        int app = 0;
        int unsent = 0;
        if (ms >= 50 || sample) {
            app = live->send_buf() ? live->send_buf()->readablebytes() : 0;
            unsent = live->unsent_bytes();
            NoteSendPending(app, unsent);
        }
        NotePktStage(kind, "handler", ms, conn_id, player, seq, app, unsent);
    }
};

// Next：这一帧已经处理完，本轮继续看下一帧。
// StopWake：这一帧把连接关掉了，本轮后面的帧不再处理。
enum class FrameStep { Next, StopWake };

// 一帧的关卡。顺序不能换：限速和长度在解析业务之前；Hello 在登录之前；
// 未绑定的业务帧在鉴权编排之前拒绝；鉴权帧不进入命令策略和 GameLogic。
FrameStep DispatchOneFrame(const std::shared_ptr<TcpConnection> &conn, InboundFrame &item) {
    const std::string &frame = item.payload;
    std::shared_ptr<TcpReplySink> tcp_sink = std::make_shared<TcpReplySink>(conn);
    GatewayConnRegistry::Bind sticky;
    const bool bound = GatewayConnRegistry::Instance().FindByConnection(conn->id(), &sticky);

    // 1. 帧速率。超限先丢这一帧，仍看后面的帧。连续超限满 10 秒则按慢连接关掉，本轮停止。
    const std::string frame_lim = GatewayConnGuard::Instance().CheckFrameRate(conn->id(), frame.size());
    if (!frame_lim.empty()) {
        ServerStats::gateway_rate_drop_frames.fetch_add(1, std::memory_order_relaxed);
        if (GatewayConnGuard::Instance().AllowRateError(conn->id()))
            SendPublicErr(tcp_sink, conn->id(), 0, gameproto::kErrRateLimited, "frame rate limited");
        if (GatewayConnGuard::Instance().RateLimitedTooLong(conn->id(), 10000)) {
            ServerStats::gateway_rate_close.fetch_add(1, std::memory_order_relaxed);
            conn->CloseForSlowClient("frame_rate");
            return FrameStep::StopWake;
        }
        return FrameStep::Next;
    }

    // 2. 读背压打开且 RPC 线程池饱和时，业务帧（rank > 1）先回 busy，留给下一轮。
    //    Hello、心跳、登录类的 rank 是 0 或 1，不在这里跳过。
    const size_t cap = static_cast<size_t>(bound ? FrameCapLogin() : FrameCapPreLogin());
    if (ReadBackpressureEnabled() && item.rank > 1 && RpcOffloadPool::Instance().Saturated()) {
        ServerStats::gateway_busy_replies.fetch_add(1, std::memory_order_relaxed);
        if (GatewayConnGuard::Instance().AllowRateError(conn->id()))
            SendPublicErr(tcp_sink, conn->id(), 0, gameproto::kErrOverloaded, "busy");
        return FrameStep::Next;
    }

    // 3. 帧长。未绑定 16KiB，已绑定 64KiB。全量快照和进图允许超过这个上限。
    const bool wide = item.ok && (item.req.has_world_snapshot() || item.req.has_enter_map());
    if (!wide && frame.size() > cap) {
        LOG_WARN << "GameTcpGateway frame too large conn#" << conn->id() << " bytes=" << frame.size();
        conn->CloseForSlowClient("frame_too_large");
        return FrameStep::StopWake;
    }
    GatewayConnGuard::Instance().NoteActivity(conn->id(), frame.size());

    // 4. 长度合法但 protobuf 解不出来：回错误并关掉连接。后面的帧不再看。
    game::GameRequest peek = item.req;
    if (!item.ok) {
        IOpsMetrics &ops_2 = OpsMetrics::Instance();
        ops_2.IncIllegalFrame();
        SendPublicErr(tcp_sink, conn->id(), 0, gameproto::kErrInvalidArgument, "invalid protobuf");
        LOG_WARN << "GameTcpGateway illegal protobuf conn#" << conn->id();
        conn->HandleClose();
        return FrameStep::StopWake;
    }

    const char *pkt_kind = ClassifyPktKind(peek);
    HandlerSpan handler_span;
    handler_span.kind = pkt_kind;
    handler_span.conn_id = conn->id();
    handler_span.player = bound ? sticky.player_id : 0;
    handler_span.seq = peek.seq();
    handler_span.live = conn.get();
    ReplyStage::Inc(pkt_kind, ReplyStage::RequestReceived);
    if (peek.seq() != 0)
        ReplyStage::NoteRequest(conn->id(), peek.seq(), pkt_kind);
    handler_span.sample = peek.has_heartbeat() || peek.has_reconnect() || peek.has_login() ||
                          peek.has_enter_map() || peek.has_query_map_lines() ||
                          peek.has_world_snapshot() || peek.has_friend_list();

    // 5. Hello。Gateway 自己回 ServerHello，不要求这条连接已经 HelloOk。
    if (peek.has_client_hello()) {
        HandleClientHelloFrame(conn, tcp_sink, peek);
        return FrameStep::Next;
    }

    // 6. 心跳。正式环境没完成 Hello 时在 HandleHeartbeatFrame 里拒绝。
    if (peek.has_heartbeat()) {
        HandleHeartbeatFrame(conn, tcp_sink, peek, bound, handler_span.t0);
        return FrameStep::Next;
    }

    // 7. 正式环境要求先 Hello，才接受 Login / Register / Reconnect。
    if (ClientHelloRequired() && !GatewayConnGuard::Instance().HelloOk(conn->id()) &&
        (peek.has_login() || peek.has_register_() || peek.has_reconnect())) {
        SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrUnauthenticated,
                      "hello required");
        return FrameStep::Next;
    }

    // 8. 还没绑定玩家。只放行白名单（Hello/心跳/登录类）和 Gateway 自己的鉴权帧。
    if (!bound && !gameproto::IsPreAuthWhitelistPayload(frame) &&
        !gameproto::IsGatewayOwnedAuthPayload(frame)) {
        SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrUnauthenticated,
                      "unauthenticated");
        return FrameStep::Next;
    }

    // 9. Login / Register / Reconnect 走 RpcOffloadPool；只有 Logout 走 PlayerSerialQueue。都不转发 GameLogic。
    if (gameproto::IsGatewayOwnedAuthPayload(frame)) {
        HandleGatewayAuthPayload(conn, tcp_sink, bound, sticky, frame, pkt_kind);
        return FrameStep::Next;
    }

    // 10. 公网命令表。Formal 下 GrantItem、MailDeliver 关闭；表里没有的 body 默认拒绝。
    {
        std::string cerr;
        if (!gameproto::AllowClientTcpPayload(frame, bound, FormalModeEnabled(), &cerr)) {
            IOpsMetrics &ops_1 = OpsMetrics::Instance();
            ops_1.IncCommandForbidden();
            SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrCommandForbidden,
                          cerr.empty() ? "command forbidden" : cerr.c_str());
            return FrameStep::Next;
        }
    }

    // 11. 聊天和按名字查人另有自己的速率，超限只丢这一帧。
    if (peek.has_chat_send()) {
        const std::string chat_lim = GatewayConnGuard::Instance().CheckChatRate(conn->id());
        if (!chat_lim.empty()) {
            SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrRateLimited,
                          "chat rate limited");
            return FrameStep::Next;
        }
    }
    if (peek.has_get_player_brief() && !peek.get_player_brief().player_name().empty()) {
        const std::string nlim = GatewayConnGuard::Instance().CheckNameQueryRate(conn->id());
        if (!nlim.empty()) {
            SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrRateLimited,
                          "name query rate limited");
            return FrameStep::Next;
        }
    }

    // 12. 组装转发用的会话。已绑定的身份以连接表为准，不用客户端自己填的 player_id 和路由。
    SessionHandle handle;
    handle.connection_id = conn->id();
    if (bound) {
        handle.player_id = sticky.player_id;
        handle.session_id = sticky.session_id;
        handle.fence_token = sticky.token;
        handle.generation = sticky.generation;
        handle.gamelogic_instance_id = sticky.gamelogic_instance_id;
        handle.map_instance_id = sticky.map_instance_id;
        handle.owner_epoch = sticky.map_owner_epoch;
        handle.route_version = sticky.route_version;
    } else {
        // 能走到这里的未绑定帧只剩注册白名单。player_id 从请求里取，后面没有粘性路由。
        handle.player_id = gameproto::ExtractPlayerIdFromRequestPayload(frame);
    }

    // 13. 已绑定：PushAck 裁剪回放；进图、切线、传送门、副本、排队、查分线走地图编排。
    if (bound) {
        if (HandlePushAckFrame(conn, tcp_sink, sticky, frame, handler_span.t0))
            return FrameStep::Next;
        game::GameRequest bound_peek;
        if (bound_peek.ParseFromString(frame) &&
            TryHandleBoundMapCommands(conn, tcp_sink, handle, bound_peek, frame, pkt_kind))
            return FrameStep::Next;
    }

    // 14. 其余业务帧交给 GameLogic。移动、聊天、邮件都从这里出去。
    ReplyStage::Inc(pkt_kind, ReplyStage::LogicDispatchStarted);
    GameRequestTransport::Get().PostPlayerRequest(handle, std::move(frame), std::move(tcp_sink));
    return FrameStep::Next;
}

}  // namespace

// 一次读事件。坏帧和读缓冲溢出在拆帧时已经关连接。
// StopWake 只出现在帧速率持续超限、单帧过大、protobuf 非法这三处，本轮剩余帧留到连接关闭流程里丢掉。
void GameTcpGateway::OnMessage(const std::shared_ptr<TcpConnection> &conn) {
    const std::chrono::steady_clock::time_point msg_t0 = std::chrono::steady_clock::now();
    struct MsgWatch {
        std::chrono::steady_clock::time_point t0;
        size_t frames = 0;
        ~MsgWatch() {
            const std::chrono::microseconds::rep us =
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0)
                    .count();
            ServerStats::gateway_onmessage_us.fetch_add(static_cast<uint64_t>(us > 0 ? us : 0),
                                                        std::memory_order_relaxed);
            ServerStats::gateway_onmessage_n.fetch_add(1, std::memory_order_relaxed);
            ServerStats::gateway_batch_frames.fetch_add(frames, std::memory_order_relaxed);
            OnMessageUsSamples().Add(us > 0 ? us : 0);
            BatchFramesSamples().Add(static_cast<int64_t>(frames));
        }
    } msg_watch{msg_t0, 0};

    Buffer *rb = conn->read_buf();
    if (!rb || rb->readablebytes() <= 0)
        return;
    ApplyReadBackpressure(conn);

    std::vector<InboundFrame> frames;
    size_t decoded_frames = 0;
    if (!DecodeAndCapInboundFrames(conn, rb, &frames, &decoded_frames))
        return;
    msg_watch.frames = decoded_frames;

    for (InboundFrame &item : frames) {
        if (DispatchOneFrame(conn, item) == FrameStep::StopWake)
            return;
    }
}
