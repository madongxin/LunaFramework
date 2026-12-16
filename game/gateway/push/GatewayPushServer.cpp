/**
 * @file GatewayPushServer.cpp
 * @brief PushBatch / Kick 的服务端实现。两个 RPC 都在 brpc 线程，不在玩家 IO 线程上写 socket。
 */
#include "GatewayPushServer.h"

#include "AoiPushSendRoute.h"
#include "GatewayConnRegistry.h"
#include "Logging.h"
#include "OpsMetrics.h"
#include "ProtoFraming.h"
#include "PublicError.h"
#include "PushAdmit.h"
#include "SendPressure.h"
#include "PushReplayCache.h"
#include "ReliableOutbox.h"
#include "game.pb.h"
#include "PushReplayStore.h"
#include <brpc/controller.h>
#include <brpc/server.h>
#include <bthread/bthread.h>

#include <cstdlib>
#include "SessionTimingConfig.h"

namespace {

/**
 * 为通过会话校验的可靠推送分配单调 `server_seq` 并落盘/入缓存以支持断线重连补发：
 * - 若为不可靠帧，或上游已显式分配过 `server_seq`，则直接沿用原值；
 * - 若 Redis/外部 `PushReplayStore` 可用则持久化追加，否则退回进程内 `PushReplayCache`。
 */
uint64_t SeqAfterSessionMatch(const ::gwpush::PushMessage &m) {
    if (!m.reliable() || m.server_seq() != 0)
        return m.server_seq();
    if (PushReplayStore::Instance().Available()) {
        return PushReplayStore::Instance().AppendReliable(m.player_id(), m.session_id(),
                                                          m.message_type(), m.payload());
    }
    const uint64_t seq = PushReplayCache::Instance().NextSeq(m.player_id());
    if (seq == 0)
        return 0;
    PushReplayEntry entry;
    entry.server_seq = seq;
    entry.message_type = m.message_type();
    entry.payload = m.payload();
    entry.reliable = true;
    PushReplayCache::Instance().Store(m.player_id(), entry);
    return seq;
}

}  // namespace

/**
 * 处理 GameLogic 定向发来的 `PushBatch` RPC（运行在 bRPC 线程）：
 * 1. 入口核对 `request->gateway_instance_id()`，与本机不一致则整批返回 `GATEWAY_MISMATCH`；
 * 2. 逐条按 `session_id` 查找 `GatewayConnRegistry` 绑定，构造 `PushBindView` / `PushMsgView`；
 * 3. 分流三条发送路径：
 *    - `aoi.delta.v1` 且可合并（纯 MOVE）：走普通 `send_frame`（进入合并槽与出口字节预算）；
 *    - `aoi.delta.v1` 且不可合并（ENTER/LEAVE）：走 `send_frame_urgent` 急送旁路，不入可靠队列以防互等阻塞；
 *    - 其他可靠推送：先锁定 `ReliableOutboxHub` 保证严格按 `server_seq` 保序入队；
 * 4. 封帧时自动识别 payload 是否已自带 4 字节大端长度头；非 AOI 的有序号消息外包 `server_push` 信封；
 * 5. 交由 `AdmitPushItem` 统一执行 fence/generation/sender 校验、序号分配与投递，并回填逐条结果与拒绝指标。
 */
void GatewayPushServiceImpl::PushBatch(::google::protobuf::RpcController *controller,
                                       const ::gwpush::PushBatchRequest *request,
                                       ::gwpush::PushBatchResponse *response,
                                       ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request) {
        response->set_ok(false);
        response->set_message("null request");
        return;
    }
    // 1) 防误投校验：PushBatch 必须定向到正确 Gateway，禁止串发
    const std::string &local_gw = GatewayPushServer::Instance().gateway_instance_id();
    if (!local_gw.empty() && !request->gateway_instance_id().empty() &&
        request->gateway_instance_id() != local_gw) {
        for (const auto &m : request->messages()) {
            auto *row = response->add_results();
            row->set_player_id(m.player_id());
            row->set_reason(gwpush::GATEWAY_MISMATCH);
            send_pressure::Reject(m.reliable(), m.message_type() == "aoi.delta.v1");
            OpsMetrics::Instance().IncReliablePushReject(
                static_cast<int>(PushAdmitReason::GatewayMismatch));
        }
        response->set_ok(false);
        response->set_rejected(static_cast<uint32_t>(request->messages_size()));
        response->set_message("gateway_instance_id mismatch");
        return;
    }
    uint32_t accepted = 0;
    uint32_t rejected = 0;
    for (const auto &m : request->messages()) {
        // 2) 按 session_id 查本机连接并构造准入视图
        GatewayConnRegistry::Bind bind;
        const bool found = GatewayConnRegistry::Instance().FindBySession(m.session_id(), &bind);
        PushBindView view;
        view.found = found;
        if (found) {
            view.player_id = bind.player_id;
            view.gateway_instance_id = bind.gateway_instance_id;
            view.token = bind.token;
            view.generation = bind.generation;
            view.has_sender =
                static_cast<bool>(m.reliable() ? bind.send_frame_urgent : bind.send_frame);
            if (!view.has_sender)
                view.has_sender = static_cast<bool>(bind.send_frame);
        }
        PushMsgView msg;
        msg.player_id = m.player_id();
        msg.fence_token = m.fence_token();
        msg.generation = m.generation();
        msg.reliable = m.reliable();
        msg.server_seq = m.server_seq();
        msg.payload = m.payload();
        const std::string payload_copy = m.payload();
        const std::string message_type = m.message_type();
        const bool reliable = m.reliable();
        const bool coalescable = m.coalescable();
        uint64_t assigned_seq = m.server_seq();
        // 3) 判定是否走 AOI 急送旁路：ENTER/LEAVE 走急送、不进可靠队列（否则写完成回调与队列锁互相等满 200ms）。
        //    纯 MOVE（coalescable）走合并槽，不走这条急送旁路。
        const bool urgent_aoi = message_type == "aoi.delta.v1" && found &&
                                !AoiDeltaUsesCoalescePath(message_type, coalescable) &&
                                static_cast<bool>(bind.send_frame_urgent);
        ReliableOutboxHub::Order order;
        if (reliable && found && !urgent_aoi)
            order = ReliableOutboxHub::Instance().Lock(bind.connection_id);
        PushAdmitEnv env;
        env.local_gateway_id = local_gw;
        env.assign_seq = [&m, &assigned_seq]() {
            assigned_seq = SeqAfterSessionMatch(m);
            return assigned_seq;
        };
        env.encode = [&](uint64_t seq, std::string *frame) {
            if (!frame)
                return false;
            frame->clear();
            const std::string &raw = payload_copy;
            // 检测上游 payload 是否已自带 4 字节大端长度前缀（若已有则剥出 body 再按需重封）
            const uint32_t be = (static_cast<uint8_t>(raw[0]) << 24) |
                                (static_cast<uint8_t>(raw[1]) << 16) |
                                (static_cast<uint8_t>(raw[2]) << 8) | static_cast<uint8_t>(raw[3]);
            std::string inner_body;
            if (be + 4 == raw.size())
                inner_body = raw.substr(4);
            else
                inner_body = raw;
            // AOI 的 ENTER/LEAVE 必须和 MOVE 一样是顶层 aoi_delta。
            // 包进 server_push 后，正在播坐标的那条路径看不到 op=3，模型就留在最后一点。
            if (seq != 0 && message_type != "aoi.delta.v1") {
                game::GameResponse env_msg;
                env_msg.set_ok(true);
                env_msg.set_message("server_push");
                auto *p = env_msg.mutable_server_push();
                p->set_server_seq(seq);
                p->set_message_type(message_type);
                p->set_payload(inner_body);
                p->set_reliable(reliable);
                p->set_coalescable(coalescable);
                std::string body;
                return env_msg.SerializeToString(&body) && gameproto::EncodeFrame(body, frame);
            }
            if (be + 4 == raw.size()) {
                *frame = raw;
                return true;
            }
            return gameproto::EncodeFrame(inner_body, frame);
        };
        env.send = [&](const std::string &frame) {
            // 纯 MOVE（coalescable）：走 send_frame → 合并槽 + 出口字节预算。
            // ENTER/LEAVE：急送，避免被可靠队列/回包堵住后观察者名单已删却发不出离开。
            if (message_type == "aoi.delta.v1" && found) {
                if (AoiDeltaUsesCoalescePath(message_type, coalescable) && bind.send_frame)
                    return bind.send_frame(frame);
                if (bind.send_frame_urgent)
                    return bind.send_frame_urgent(frame);
            }
            if (reliable && found && order.q)
                return ReliableOutboxHub::Instance().Accept(order, assigned_seq, frame);
            return GatewayConnRegistry::Instance().SendBySession(m.session_id(), frame, false);
        };
        // 4) 统一准入判定并记录单条推送结果与拒绝指标
        const PushAdmitOut decision = AdmitPushItem(msg, view, env);
        auto *row = response->add_results();
        row->set_player_id(m.player_id());
        row->set_server_seq(decision.server_seq);
        row->set_queued(decision.queued);
        row->set_replay_pending(decision.replay_pending);
        row->set_reason(static_cast<gwpush::PushRejectReason>(static_cast<int>(decision.reason)));
        if (decision.queued) {
            ++accepted;
            continue;
        }
        ++rejected;
        send_pressure::Reject(reliable, message_type == "aoi.delta.v1");
        OpsMetrics::Instance().IncReliablePushReject(static_cast<int>(decision.reason));
    }
    response->set_ok(true);
    response->set_accepted(accepted);
    response->set_rejected(rejected);
    response->set_message("ok");
}

/**
 * 处理 `KickConnection` RPC（运行在 bRPC 线程）：
 * 1. 构造 `session_replaced` 客户端提示帧（携带 reason_code 与服务端时间戳）；
 * 2. 读取宽限关闭时长（默认 3.0s，可由环境变量覆盖），保证提示帧有时间刷给客户端；
 * 3. 通过 `NotifyAndCloseIfMatch` 按 `player_id + session_id + generation` 精确匹配旧连接，
 *    generation 不匹配时绝不误关正在登录的新连接。
 */
void GatewayPushServiceImpl::KickConnection(::google::protobuf::RpcController *controller,
                                            const ::gwpush::KickConnectionRequest *request,
                                            ::gwpush::KickConnectionResponse *response,
                                            ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->player_id() == 0) {
        response->set_ok(false);
        response->set_message("invalid kick");
        return;
    }
    const char *reason = request->reason().empty() ? "SESSION_REPLACED" : request->reason().c_str();
    game::GameResponse notify;
    notify.set_ok(true);
    notify.set_seq(0);
    notify.set_message("session replaced");
    notify.set_error_code("OK");
    notify.set_server_time_ms(gameproto::PublicNowMs());
    auto *body = notify.mutable_session_replaced();
    body->set_reason_code(reason);
    body->set_server_time_ms(notify.server_time_ms());
    body->set_message("logged in elsewhere");
    std::string payload;
    std::string frame;
    if (!notify.SerializeToString(&payload) || !gameproto::EncodeFrame(payload, &frame))
        frame.clear();
    double grace = 3.0;
    if (!SessionReplaceGraceSecFromEnv(&grace))
        KickNotifyGraceMsFromEnv(&grace);
    const bool closed = GatewayConnRegistry::Instance().NotifyAndCloseIfMatch(
        request->player_id(), request->session_id(), request->generation(), frame, grace);
    response->set_ok(true);
    response->set_closed(closed);
    response->set_message(closed ? "closed" : "not_found");
    LOG_INFO << "KickConnection player=" << request->player_id() << " gen=" << request->generation()
             << " closed=" << closed << " reason=" << reason;
}

GatewayPushServer &GatewayPushServer::Instance() {
    static GatewayPushServer g;
    return g;
}

GatewayPushServer::~GatewayPushServer() { Stop(); }

/** 启动内网 Push bRPC 服务（`service_` 由本类 `unique_ptr` 管理所有权，不移交 brpc::Server）。 */
bool GatewayPushServer::Start(const std::string &listen_addr, int idle_timeout_sec) {
    if (running_)
        return true;
    server_ = std::make_unique<brpc::Server>();
    service_ = std::make_unique<GatewayPushServiceImpl>();
    if (server_->AddService(service_.get(), brpc::SERVER_DOESNT_OWN_SERVICE) != 0) {
        LOG_ERROR << "GatewayPushServer AddService failed";
        return false;
    }
    brpc::ServerOptions options;
    options.idle_timeout_sec = idle_timeout_sec;
    if (server_->Start(listen_addr.c_str(), &options) != 0) {
        LOG_ERROR << "GatewayPushServer Start failed " << listen_addr;
        return false;
    }
    listen_addr_ = listen_addr;
    running_ = true;
    OpsMetrics::Instance().SetBrpcWorkerThreads(bthread_getconcurrency());
    LOG_INFO << "GatewayPushServer listening on " << listen_addr_ << " gw=" << gateway_instance_id_;
    return true;
}

/** 优雅停服并等待所有 bRPC 请求退出后再销毁 `server_` 与 `service_`。 */
void GatewayPushServer::Stop() {
    if (!server_)
        return;
    server_->Stop(0);
    server_->Join();
    server_.reset();
    service_.reset();
    running_ = false;
}
