/** Gateway 本地应答的握手、心跳和推送确认。认证帧仍交给独立的认证编排。 */
#include "GameTcpGatewayControlFrames.h"
#include "GameTcpGatewayInternal.h"

#include "AoiEvidence.h"
#include "Buffer.h"
#include "EventLoop.h"
#include "FormalMode.h"
#include "GatewayConnGuard.h"
#include "Logging.h"
#include "MapCatalog.h"
#include "OpsMetrics.h"
#include "ProtocolHandshake.h"
#include "ProtoFraming.h"
#include "PublicError.h"
#include "PushReplayStore.h"
#include "ReplySink.h"
#include "ReplyStage.h"
#include "SceneKind.h"
#include "TcpConnection.h"
#include "TcpReplySink.h"
#include "game.pb.h"

#include <atomic>

namespace game_tcp_gateway_internal {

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
        OpsMetrics::Instance().IncHelloOk();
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
        OpsMetrics::Instance().IncHelloFail();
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
        OpsMetrics::Instance().IncHeartbeatLimited();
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
        OpsMetrics::Instance().IncReplyGenerated();
        hb_rc = SubmitControlOnLoop(conn, peek.seq(), "heartbeat", out);
    } else {
        ReplyStage::Inc("heartbeat", ReplyStage::ConnectionClosedBeforeReply);
    }
    const auto hb_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - handler_t0)
                           .count();
    if (hb_ms >= 500) {
        OpsMetrics::Instance().IncSlowReply("heartbeat");
        LOG_WARN << "slow heartbeat conn#" << conn->id() << " ms=" << hb_ms
                 << " wrote=" << (hb_rc > 0 ? 1 : 0) << " queued=" << (hb_rc == 0 ? 1 : 0)
                 << " send_buf=" << (conn->send_buf() ? conn->send_buf()->readablebytes() : 0)
                 << " unsent=" << conn->unsent_bytes()
                 << " loop_todo=" << (conn->loop() ? conn->loop()->TodoDepth() : 0);
    }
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
                OpsMetrics::Instance().IncPushAckOk();
                ack_msg = "acked";
            } else if (ar.status == PushReplayStore::AckStatus::Duplicate) {
                OpsMetrics::Instance().IncPushAckDuplicate();
                ack_msg = "acked";
            } else if (ar.status == PushReplayStore::AckStatus::Ahead) {
                OpsMetrics::Instance().IncPushAckAheadRejected();
                ack_msg = ar.error_code.empty() ? "ERR_ACK_AHEAD" : ar.error_code;
            } else if (ar.status == PushReplayStore::AckStatus::Stale) {
                OpsMetrics::Instance().IncPushAckStaleRejected();
                ack_msg = gameproto::kErrAoiResyncRequired;
            } else if (ar.status == PushReplayStore::AckStatus::Gap) {
                OpsMetrics::Instance().IncPushAckGap();
                ack_msg = gameproto::kErrAoiResyncRequired;
            } else {
                ack_msg = ar.error_code.empty() ? "ack rejected" : ar.error_code;
            }
        } else {
            ack_msg = "ERR_ACK_UNAVAILABLE";
        }
    } else {
        OpsMetrics::Instance().IncPushAckStaleRejected();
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
        OpsMetrics::Instance().IncReplyGenerated();
        ack_rc = SubmitControlOnLoop(conn, peek.seq(), "push_ack", out);
    } else {
        ReplyStage::Inc("push_ack", ReplyStage::ConnectionClosedBeforeReply);
    }
    const auto ack_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - handler_t0)
                            .count();
    if (ack_ms >= 500) {
        OpsMetrics::Instance().IncSlowReply("push_ack");
        LOG_WARN << "slow push_ack conn#" << conn->id() << " ms=" << ack_ms
                 << " wrote=" << (ack_rc > 0 ? 1 : 0) << " queued=" << (ack_rc == 0 ? 1 : 0)
                 << " send_buf=" << (conn->send_buf() ? conn->send_buf()->readablebytes() : 0)
                 << " unsent=" << conn->unsent_bytes()
                 << " loop_todo=" << (conn->loop() ? conn->loop()->TodoDepth() : 0);
    }
    return true;
}

}  // namespace game_tcp_gateway_internal
