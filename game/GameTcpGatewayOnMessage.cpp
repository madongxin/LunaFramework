/**
 * @file GameTcpGatewayOnMessage.cpp
 * @brief GameTcpGateway::OnMessage（原样搬迁）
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
#ifdef WEBSERVER_ENABLE_BRPC
#include <atomic>
#include <bthread/countdown_event.h>
#include <butil/time.h>
#endif

#ifdef WEBSERVER_ENABLE_REDIS
#include "PushReplayStore.h"
#include "SessionStore.h"
#ifdef WEBSERVER_ENABLE_BRPC
#include "GatewayAuthClients.h"
#include "GatewayEnterMapOrchestrator.h"
#include "GatewayLoginOrchestrator.h"
#include "GatewayLogoutPolicy.h"
#include "SessionRpcClient.h"
#endif
#endif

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

/** 流式拆帧：预鉴权/登录编排或投递串行队列；坏帧关连。 */
void GameTcpGateway::OnMessage(const std::shared_ptr<TcpConnection> &conn) {
    const auto msg_t0 = std::chrono::steady_clock::now();
    struct MsgWatch {
        std::chrono::steady_clock::time_point t0;
        size_t frames = 0;
        ~MsgWatch() {
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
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
    if (ReadBackpressureEnabled()) {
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

    const size_t nread = static_cast<size_t>(rb->readablebytes());
    OpsMetrics::Instance().AddGatewayRxBytes(nread);

    std::vector<InboundFrame> frames;
    const std::string raw = rb->PeekAllAsString();
    size_t offset = 0;
    size_t parses = 0;
    constexpr size_t kScanCap = 256;
    if (!DecodeInboundFrames(raw, kScanCap, &frames, &offset, &parses)) {
        OpsMetrics::Instance().IncIllegalFrame();
        LOG_WARN << "GameTcpGateway invalid frame conn#" << conn->id()
                 << " stream_bytes=" << raw.size();
        rb->RetrieveAll();
        conn->HandleClose();
        return;
    }
    (void)parses;
    for (size_t i = 0; i < frames.size(); ++i)
        OpsMetrics::Instance().AddGatewayRxFrames(1);
    if (offset > 0)
        rb->Retrieve(static_cast<int>(offset));
    if (frames.size() > 1) {
        std::stable_sort(frames.begin(), frames.end(),
                         [](const InboundFrame &a, const InboundFrame &b) { return a.rank < b.rank; });
    }
    if (static_cast<size_t>(rb->readablebytes()) > conn->max_read_buf_bytes()) {
        LOG_WARN << "GameTcpGateway stream overflow conn#" << conn->id();
        rb->RetrieveAll();
        conn->HandleClose();
        return;
    }
    const size_t kMaxFramesPerWake = static_cast<size_t>(FramesPerWake());
    msg_watch.frames = frames.size();
    if (frames.size() > kMaxFramesPerWake) {
        std::string putback;
        for (size_t i = kMaxFramesPerWake; i < frames.size(); ++i) {
            std::string encoded;
            if (gameproto::EncodeFrame(frames[i].payload, &encoded))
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
        frames.resize(kMaxFramesPerWake);
    }

    for (auto &item : frames) {
        const std::string &frame = item.payload;
        auto tcp_sink = std::make_shared<TcpReplySink>(conn);
        GatewayConnRegistry::Bind sticky;
        const bool bound =
            GatewayConnRegistry::Instance().FindByConnection(conn->id(), &sticky);

        const std::string frame_lim =
            GatewayConnGuard::Instance().CheckFrameRate(conn->id(), frame.size());
        if (!frame_lim.empty()) {
            ServerStats::gateway_rate_drop_frames.fetch_add(1, std::memory_order_relaxed);
            if (GatewayConnGuard::Instance().AllowRateError(conn->id()))
                SendPublicErr(tcp_sink, conn->id(), 0, gameproto::kErrRateLimited, "frame rate limited");
            if (GatewayConnGuard::Instance().RateLimitedTooLong(conn->id(), 10000)) {
                ServerStats::gateway_rate_close.fetch_add(1, std::memory_order_relaxed);
                conn->CloseForSlowClient("frame_rate");
                return;
            }
            continue;
        }
        const size_t cap = static_cast<size_t>(bound ? FrameCapLogin() : FrameCapPreLogin());
        if (ReadBackpressureEnabled() && item.rank > 1 && RpcOffloadPool::Instance().Saturated()) {
            ServerStats::gateway_busy_replies.fetch_add(1, std::memory_order_relaxed);
            if (GatewayConnGuard::Instance().AllowRateError(conn->id()))
                SendPublicErr(tcp_sink, conn->id(), 0, gameproto::kErrOverloaded, "busy");
            continue;
        }
        const bool wide = item.ok && (item.req.has_world_snapshot() || item.req.has_enter_map());
        if (!wide && frame.size() > cap) {
            LOG_WARN << "GameTcpGateway frame too large conn#" << conn->id() << " bytes=" << frame.size();
            conn->CloseForSlowClient("frame_too_large");
            return;
        }
        GatewayConnGuard::Instance().NoteActivity(conn->id(), frame.size());

        game::GameRequest peek = item.req;
        if (!item.ok) {
            OpsMetrics::Instance().IncIllegalFrame();
            SendPublicErr(tcp_sink, conn->id(), 0, gameproto::kErrInvalidArgument, "invalid protobuf");
            LOG_WARN << "GameTcpGateway illegal protobuf conn#" << conn->id();
            conn->HandleClose();
            return;
        }

        const char *pkt_kind = "other";
        if (peek.has_client_hello())
            pkt_kind = "hello";
        else if (peek.has_heartbeat())
            pkt_kind = "heartbeat";
        else if (peek.has_reconnect())
            pkt_kind = "reconnect";
        else if (peek.has_login())
            pkt_kind = "login";
        else if (peek.has_register_())
            pkt_kind = "register";
        else if (peek.has_enter_map())
            pkt_kind = "enter_map";
        else if (peek.has_query_map_lines())
            pkt_kind = "query_lines";
        else if (peek.has_move())
            pkt_kind = "move";
        else if (peek.has_world_snapshot())
            pkt_kind = "snapshot";
        else if (peek.has_friend_list())
            pkt_kind = "friend";
        else if (peek.has_push_ack())
            pkt_kind = "push_ack";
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
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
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
        } handler_span;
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

        if (peek.has_client_hello()) {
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
                LOG_WARN << "ClientHello fail conn#" << conn->id()
                         << " code=" << hello.error_code();
            }
            std::string body, out;
            if (outer.SerializeToString(&body) && gameproto::EncodeFrame(body, &out))
                tcp_sink->SendFrame(out);
            continue;
        }

        if (peek.has_heartbeat()) {
            AoiNoteHeartbeatRequest();
            if (ClientHelloRequired() && !GatewayConnGuard::Instance().HelloOk(conn->id())) {
                SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrUnauthenticated,
                              "hello required");
                continue;
            }
            const std::string hb_lim =
                GatewayConnGuard::Instance().CheckHeartbeatRate(conn->id(), bound);
            if (!hb_lim.empty()) {
                OpsMetrics::Instance().IncHeartbeatLimited();
                SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrRateLimited,
                              "heartbeat rate limited");
                continue;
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
                                   std::chrono::steady_clock::now() - handler_span.t0)
                                   .count();
            if (hb_ms >= 500) {
                OpsMetrics::Instance().IncSlowReply("heartbeat");
                LOG_WARN << "slow heartbeat conn#" << conn->id() << " ms=" << hb_ms
                         << " wrote=" << (hb_rc > 0 ? 1 : 0) << " queued=" << (hb_rc == 0 ? 1 : 0)
                         << " send_buf="
                         << (conn->send_buf() ? conn->send_buf()->readablebytes() : 0)
                         << " unsent=" << conn->unsent_bytes()
                         << " loop_todo=" << (conn->loop() ? conn->loop()->TodoDepth() : 0);
            }
            continue;
        }

        if (ClientHelloRequired() && !GatewayConnGuard::Instance().HelloOk(conn->id()) &&
            (peek.has_login() || peek.has_register_() || peek.has_reconnect())) {
            SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrUnauthenticated,
                          "hello required");
            continue;
        }

#ifdef WEBSERVER_ENABLE_BRPC
        // 登录前白名单；未绑定业务命令 fail-closed
        if (!bound && !gameproto::IsPreAuthWhitelistPayload(frame) &&
            !gameproto::IsGatewayOwnedAuthPayload(frame)) {
            SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrUnauthenticated,
                          "unauthenticated");
            continue;
        }

        // Login / Logout / Reconnect：投递到 PlayerSerialQueue，避免阻塞 Reactor
        if (gameproto::IsGatewayOwnedAuthPayload(frame)) {
            game::GameRequest peek;
            peek.ParseFromString(frame);
            // 摘流：拒绝新 Login/Register；Reconnect/Logout 仍放行以便迁移
            if (ServiceHealth::Instance().draining() &&
                (peek.has_login() || peek.has_register_())) {
                OpsMetrics::Instance().IncDrainReject();
                SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrOverloaded,
                              "gateway draining");
                continue;
            }
            const std::string auth_lim = GatewayConnGuard::Instance().CheckAuthCommandRate(conn->id());
            if (!auth_lim.empty() && (peek.has_login() || peek.has_register_())) {
                SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrRateLimited,
                              "auth rate limited");
                continue;
            }
            const uint64_t shard_key = bound                          ? sticky.player_id
                                       : peek.has_login()              ? peek.login().player_id()
                                       : peek.has_reconnect()          ? peek.reconnect().player_id()
                                       : peek.has_logout()             ? peek.logout().player_id()
                                                                       : conn->id();
            const uint64_t conn_id = conn->id();
            const std::string gw = g_gateway_id;
            auto sink = tcp_sink;
            std::string payload = frame;

            // Register/Logout 不占用 Login/Reconnect 流程槽；Login/Reconnect 同时仅一个
            uint64_t flow_gen = 0;
            const bool needs_flow = peek.has_login() || peek.has_reconnect();
            bool admission_held = false;
            if (needs_flow) {
                if (!LoginAdmission::Instance().TryAcquire(peek.has_reconnect())) {
                    SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrOverloaded,
                                  "login admission");
                    continue;
                }
                admission_held = true;
            }
            if (needs_flow && !GatewayAuthFlow::Instance().TryBegin(conn_id, &flow_gen)) {
                if (admission_held)
                    LoginAdmission::Instance().Release();
                SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrOverloaded,
                              "auth flow in progress");
                continue;
            }

            auto finish = [sink, conn_id, flow_gen, needs_flow](
                              bool ok, std::string out, gameproto::GatewayLoginRoute route,
                              bool is_login, bool is_reconnect, bool is_register) {
                if (is_login) {
                    if (ok)
                        OpsMetrics::Instance().IncLoginOk();
                    else
                        OpsMetrics::Instance().IncLoginFail();
                    if (ok && route.player_id != 0) {
                        if (GatewayAuthFlow::Instance().AcceptCallback(conn_id, flow_gen)) {
                            RememberBind(conn_id, route.player_id, route.fence_token,
                                         route.session_id, route.generation, sink, &route);
                        } else {
                            gameproto::CompensateGatewaySession(route.player_id, route.session_id,
                                                                route.fence_token, route.generation);
                            LOG_WARN << "login bind skipped (stale flow/conn) player="
                                     << route.player_id << " conn=" << conn_id;
                            out.clear();
                        }
                    }
                } else if (is_register) {
                    if (ok)
                        OpsMetrics::Instance().IncRegisterOk();
                    else
                        OpsMetrics::Instance().IncRegisterFail();
                } else if (is_reconnect) {
                    if (ok)
                        OpsMetrics::Instance().IncReconnectOk();
                    else
                        OpsMetrics::Instance().IncReconnectFail();
                    if (ok && route.player_id != 0) {
                        if (GatewayAuthFlow::Instance().AcceptCallback(conn_id, flow_gen)) {
                            RememberBind(conn_id, route.player_id, route.fence_token,
                                         route.session_id, route.generation, sink, &route);
                            if (!out.empty() && sink &&
                                GatewayAuthFlow::Instance().Alive(conn_id)) {
                                sink->SendFrame(out);
                                out.clear();
                                for (const auto &pl : route.pending_push_payloads) {
                                    std::string frame;
                                    if (pl.size() >= 4) {
                                        const uint32_t be =
                                            (static_cast<uint8_t>(pl[0]) << 24) |
                                            (static_cast<uint8_t>(pl[1]) << 16) |
                                            (static_cast<uint8_t>(pl[2]) << 8) |
                                            static_cast<uint8_t>(pl[3]);
                                        if (be + 4 == pl.size())
                                            frame = pl;
                                    }
                                    if (frame.empty() && !gameproto::EncodeFrame(pl, &frame))
                                        continue;
                                    GatewayConnRegistry::Instance().SendBySession(route.session_id,
                                                                                frame);
                                }
                            }
                        } else {
                            gameproto::CompensateGatewaySession(route.player_id, route.session_id,
                                                                route.fence_token, route.generation);
                            LOG_WARN << "reconnect bind skipped (stale flow/conn) player="
                                     << route.player_id << " conn=" << conn_id;
                            out.clear();
                        }
                    }
                }
                if (needs_flow) {
                    GatewayAuthFlow::Instance().End(conn_id, flow_gen);
                    LoginAdmission::Instance().Release();
                }
                if (!out.empty() && sink &&
                    (!needs_flow || GatewayAuthFlow::Instance().Alive(conn_id))) {
                    sink->SendFrame(out);
                }
            };

            bool started = false;
            ReplyStage::Inc(pkt_kind, ReplyStage::LogicDispatchStarted);
            if (peek.has_login()) {
                started = gameproto::BeginOrchestrateGatewayLogin(
                    gw, conn_id, payload, shard_key,
                    [finish](bool ok, std::string out, gameproto::GatewayLoginRoute route) {
                        finish(ok, std::move(out), std::move(route), true, false, false);
                    });
            } else if (peek.has_register_()) {
                started = gameproto::BeginOrchestrateGatewayRegister(
                    payload, shard_key,
                    [finish](bool ok, std::string out, gameproto::GatewayLoginRoute route) {
                        finish(ok, std::move(out), std::move(route), false, false, true);
                    });
            } else if (peek.has_reconnect()) {
                started = gameproto::BeginOrchestrateGatewayReconnect(
                    gw, conn_id, payload, shard_key,
                    [finish](bool ok, std::string out, gameproto::GatewayLoginRoute route) {
                        finish(ok, std::move(out), std::move(route), false, true, false);
                    });
            } else {
                started = PlayerSerialQueue::Instance().TryPost(
                    shard_key, [gw, conn_id, payload, sink]() {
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
                            auto *body = rsp.mutable_logout();
                            body->set_ok(true);
                            body->set_message("already offline");
                            std::string b;
                            if (rsp.SerializeToString(&b))
                                gameproto::EncodeFrame(b, &out);
                            lr.encoded = !out.empty();
                            lr.session_ok = true;
                            lr.logic_ok = true;
                        } else {
                            (void)gameproto::OrchestrateGatewayLogout(gw, conn_id, payload, &out,
                                                                      &lr);
                            if (lr.clear_bind)
                                MarkAuthoritativeLogout(conn_id);
                        }
                        if (!out.empty() && sink)
                            sink->SendFrame(out);
                    });
            }
            if (!started) {
                if (needs_flow) {
                    GatewayAuthFlow::Instance().End(conn_id, flow_gen);
                    LoginAdmission::Instance().Release();
                }
                OpsMetrics::Instance().IncQueueOverload();
                SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrOverloaded,
                              "queue overloaded");
            }
            continue;
        }
#endif

        // 公网命令策略：Formal 封闭 GrantItem/MailDeliver；未登记 body 默认拒绝
        {
            std::string cerr;
            if (!gameproto::AllowClientTcpPayload(frame, bound, FormalModeEnabled(), &cerr)) {
                OpsMetrics::Instance().IncCommandForbidden();
                SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrCommandForbidden,
                              cerr.empty() ? "command forbidden" : cerr.c_str());
                continue;
            }
        }

        if (peek.has_chat_send()) {
            const std::string chat_lim = GatewayConnGuard::Instance().CheckChatRate(conn->id());
            if (!chat_lim.empty()) {
                SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrRateLimited,
                              "chat rate limited");
                continue;
            }
        }
        if (peek.has_get_player_brief() && !peek.get_player_brief().player_name().empty()) {
            const std::string nlim = GatewayConnGuard::Instance().CheckNameQueryRate(conn->id());
            if (!nlim.empty()) {
                SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrRateLimited,
                              "name query rate limited");
                continue;
            }
        }

        SessionHandle handle;
        handle.connection_id = conn->id();
        if (bound) {
            // 覆盖客户端身份：不信任自报 player_id / route
            handle.player_id = sticky.player_id;
            handle.session_id = sticky.session_id;
            handle.fence_token = sticky.token;
            handle.generation = sticky.generation;
            handle.gamelogic_instance_id = sticky.gamelogic_instance_id;
            handle.map_instance_id = sticky.map_instance_id;
            handle.owner_epoch = sticky.map_owner_epoch;
            handle.route_version = sticky.route_version;
        } else {
            // 仅 Register 等白名单可到此（尚未绑定）
            handle.player_id = gameproto::ExtractPlayerIdFromRequestPayload(frame);
        }

#ifdef WEBSERVER_ENABLE_BRPC
        if (bound) {
            game::GameRequest peek;
            if (peek.ParseFromString(frame) && peek.has_push_ack()) {
                game::GameResponse rsp;
                rsp.set_seq(peek.seq());
                auto *ack = rsp.mutable_push_ack();
                const uint64_t pid = sticky.player_id != 0 ? sticky.player_id
                                                          : peek.push_ack().player_id();
                const uint64_t aseq = peek.push_ack().ack_server_seq();
                const std::string ack_sid = peek.push_ack().session_id().empty()
                                               ? sticky.session_id
                                               : peek.push_ack().session_id();
                const std::string ack_fence = peek.push_ack().fence_token().empty()
                                                 ? sticky.token
                                                 : peek.push_ack().fence_token();
                const uint64_t ack_gen = peek.push_ack().generation() != 0
                                            ? peek.push_ack().generation()
                                            : sticky.generation;
                bool ok_ack = false;
                std::string ack_msg = "ack rejected";
                uint64_t trimmed = 0;
                // 仅当前 session/fence/generation 可裁剪；旧 Session ACK 不得影响新 Session
                if (pid == sticky.player_id && aseq > 0 && ack_sid == sticky.session_id &&
                    (ack_fence.empty() || ack_fence == sticky.token) &&
                    (ack_gen == 0 || ack_gen == sticky.generation)) {
#ifdef WEBSERVER_ENABLE_REDIS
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
#else
                    ack_msg = "ERR_ACK_UNAVAILABLE";
#endif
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
                                        std::chrono::steady_clock::now() - handler_span.t0)
                                        .count();
                if (ack_ms >= 500) {
                    OpsMetrics::Instance().IncSlowReply("push_ack");
                    LOG_WARN << "slow push_ack conn#" << conn->id() << " ms=" << ack_ms
                             << " wrote=" << (ack_rc > 0 ? 1 : 0)
                             << " queued=" << (ack_rc == 0 ? 1 : 0)
                             << " send_buf="
                             << (conn->send_buf() ? conn->send_buf()->readablebytes() : 0)
                             << " unsent=" << conn->unsent_bytes()
                             << " loop_todo=" << (conn->loop() ? conn->loop()->TodoDepth() : 0);
                }
                continue;
            }
            // EnterMap：在 PlayerSerialQueue 编排 Transfer，禁止 Reactor 同步等 brpc
            if (peek.has_enqueue_map()) {
                const uint64_t conn_id = conn->id();
                auto sink = tcp_sink;
                SessionHandle h = handle;
                std::string payload = frame;
                ReplyStage::Inc(pkt_kind, ReplyStage::LogicDispatchStarted);
                if (!gameproto::BeginOrchestrateGatewayEnqueueMap(
                        h, payload,
                        [conn_id, sink](bool ok, std::string out, SessionHandle) {
                            (void)ok;
                            (void)conn_id;
                            if (!out.empty() && sink)
                                sink->SendFrame(out);
                        })) {
                    OpsMetrics::Instance().IncQueueOverload();
                    SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrOverloaded,
                                  "queue overloaded");
                }
                continue;
            }
            if (peek.has_switch_line()) {
                if (ServiceHealth::Instance().draining()) {
                    OpsMetrics::Instance().IncDrainReject();
                    SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrOverloaded,
                                  "gateway draining");
                    continue;
                }
                const uint64_t conn_id = conn->id();
                auto sink = tcp_sink;
                SessionHandle h = handle;
                std::string payload = frame;
                ReplyStage::Inc(pkt_kind, ReplyStage::LogicDispatchStarted);
                if (!gameproto::BeginOrchestrateGatewaySwitchLine(
                        h, payload,
                        [conn_id, sink](bool ok, std::string out, SessionHandle route) {
                            if (ok) {
                                GatewayConnRegistry::Instance().ApplyRoute(
                                    conn_id, route.gamelogic_instance_id, route.map_instance_id,
                                    route.owner_epoch, route.route_version);
                            }
                            (void)ok;
                            if (!out.empty() && sink)
                                sink->SendFrame(out);
                        })) {
                    OpsMetrics::Instance().IncQueueOverload();
                    SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrOverloaded,
                                  "queue overloaded");
                }
                continue;
            }
            if (peek.has_create_dungeon()) {
                const uint64_t conn_id = conn->id();
                auto sink = tcp_sink;
                SessionHandle h = handle;
                std::string payload = frame;
                ReplyStage::Inc(pkt_kind, ReplyStage::LogicDispatchStarted);
                if (!gameproto::BeginOrchestrateGatewayCreateDungeon(
                        h, payload,
                        [conn_id, sink](bool ok, std::string out, SessionHandle) {
                            (void)ok;
                            (void)conn_id;
                            if (!out.empty() && sink)
                                sink->SendFrame(out);
                        })) {
                    OpsMetrics::Instance().IncQueueOverload();
                    SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrOverloaded,
                                  "queue overloaded");
                }
                continue;
            }
            if (peek.has_interact_portal()) {
                if (ServiceHealth::Instance().draining()) {
                    OpsMetrics::Instance().IncDrainReject();
                    SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrOverloaded,
                                  "gateway draining");
                    continue;
                }
                const uint64_t conn_id = conn->id();
                auto sink = tcp_sink;
                SessionHandle h = handle;
                std::string payload = frame;
                ReplyStage::Inc(pkt_kind, ReplyStage::LogicDispatchStarted);
                if (!gameproto::BeginOrchestrateGatewayInteractPortal(
                        h, payload,
                        [conn_id, sink](bool ok, std::string out, SessionHandle route) {
                            if (ok) {
                                GatewayConnRegistry::Instance().ApplyRoute(
                                    conn_id, route.gamelogic_instance_id, route.map_instance_id,
                                    route.owner_epoch, route.route_version);
                            }
                            (void)ok;
                            if (!out.empty() && sink)
                                sink->SendFrame(out);
                        })) {
                    OpsMetrics::Instance().IncQueueOverload();
                    SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrOverloaded,
                                  "queue overloaded");
                }
                continue;
            }
            if (peek.has_query_map_lines()) {
                const uint64_t conn_id = conn->id();
                auto sink = tcp_sink;
                SessionHandle h = handle;
                std::string payload = frame;
                ReplyStage::Inc(pkt_kind, ReplyStage::LogicDispatchStarted);
                if (!gameproto::BeginOrchestrateGatewayQueryMapLines(
                        h, payload,
                        [conn_id, sink](bool ok, std::string out, SessionHandle) {
                            (void)ok;
                            (void)conn_id;
                            if (!out.empty() && sink)
                                sink->SendFrame(out);
                        })) {
                    OpsMetrics::Instance().IncQueueOverload();
                    SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrOverloaded,
                                  "queue overloaded");
                }
                continue;
            }
            if (peek.has_enter_map()) {
                if (ServiceHealth::Instance().draining()) {
                    OpsMetrics::Instance().IncDrainReject();
                    SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrOverloaded,
                                  "gateway draining");
                    continue;
                }
                const uint64_t conn_id = conn->id();
                auto sink = tcp_sink;
                SessionHandle h = handle;
                std::string payload = frame;
                ReplyStage::Inc(pkt_kind, ReplyStage::LogicDispatchStarted);
                if (!gameproto::BeginOrchestrateGatewayEnterMap(
                        h, payload,
                        [conn_id, sink](bool ok, std::string out, SessionHandle route) {
                            if (ok) {
                                GatewayConnRegistry::Instance().ApplyRoute(
                                    conn_id, route.gamelogic_instance_id, route.map_instance_id,
                                    route.owner_epoch, route.route_version);
                            }
                            (void)ok;
                            if (!out.empty() && sink)
                                sink->SendFrame(out);
                        })) {
                    OpsMetrics::Instance().IncQueueOverload();
                    SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrOverloaded,
                                  "queue overloaded");
                }
                continue;
            }
        }
#endif

        ReplyStage::Inc(pkt_kind, ReplyStage::LogicDispatchStarted);
        GameRequestTransport::Get().PostPlayerRequest(handle, std::move(frame),
                                                     std::move(tcp_sink));
    }
}
