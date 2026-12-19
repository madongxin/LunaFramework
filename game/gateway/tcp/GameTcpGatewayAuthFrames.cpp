/**
 * @file GameTcpGatewayAuthFrames.cpp
 * @brief 认证帧准入、异步投递、绑定补偿和回包。
 */
#include "GameTcpGatewayAuthFrames.h"

#include "GameTcpGatewayInternal.h"
#include "GatewayLoginRoute.h"
#include "ReplySink.h"
#include "TcpConnection.h"
#include "GatewayAuthFlow.h"
#include "GatewayConnGuard.h"
#include "GatewayAuth.h"
#include "GatewayLogoutPolicy.h"
#include "Logging.h"
#include "LoginAdmission.h"
#include "OpsMetrics.h"
#include "PlayerSerialQueue.h"
#include "ProtoFraming.h"
#include "PublicError.h"
#include "ReplyStage.h"
#include "ServiceHealth.h"
#include "game.pb.h"

#include <utility>

namespace game_tcp_gateway_internal {
namespace {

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

/** 释放 Login/Reconnect 占用的 GatewayAuthFlow 代次槽与 LoginAdmission 全局准入名额。 */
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
    gateway::CompensateSession(route.player_id, route.session_id, route.fence_token,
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
        if (ok)
            OpsMetrics::Instance().IncLoginOk();
        else
            OpsMetrics::Instance().IncLoginFail();
        if (ok && route.player_id != 0)
            MaybeRememberBindOrCompensate(kind, sink, conn_id, flow_gen, route, &out);
    } else if (kind == GatewayAuthKind::Register) {
        if (ok)
            OpsMetrics::Instance().IncRegisterOk();
        else
            OpsMetrics::Instance().IncRegisterFail();
    } else if (kind == GatewayAuthKind::Reconnect) {
        if (ok)
            OpsMetrics::Instance().IncReconnectOk();
        else
            OpsMetrics::Instance().IncReconnectFail();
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
        (void)gateway::Logout(gw, conn_id, payload, &out, &lr);
        if (lr.clear_bind)
            MarkAuthoritativeLogout(conn_id);
    }
    if (!out.empty() && sink)
        sink->SendFrame(out);
}

}  // namespace

// 摘流时只拒绝新的 Login/Register；Reconnect/Logout 继续，方便把人迁走或下线。
// 回调回来时用 flow_gen 确认还是这一轮。队列没投递出去时，占过的槽在这里释放。
bool HandleGatewayAuthPayload(const std::shared_ptr<TcpConnection> &conn,
                              const std::shared_ptr<ReplySink> &tcp_sink, bool bound,
                              const GatewayConnRegistry::Bind &sticky, const std::string &frame,
                              const char *pkt_kind) {
    game::GameRequest peek;
    peek.ParseFromString(frame);
    // 摘流：拒绝新 Login/Register；Reconnect/Logout 仍放行以便迁移
    if (ServiceHealth::Instance().draining() && (peek.has_login() || (peek.has_register_() || peek.has_account_login() || peek.has_list_characters() || peek.has_create_character() || peek.has_delete_character()))) {
        OpsMetrics::Instance().IncDrainReject();
        SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrOverloaded,
                      "gateway draining");
        return true;
    }
    const std::string auth_lim = GatewayConnGuard::Instance().CheckAuthCommandRate(conn->id());
    if (!auth_lim.empty() && (peek.has_login() || (peek.has_register_() || peek.has_account_login() || peek.has_list_characters() || peek.has_create_character() || peek.has_delete_character()))) {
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
        started = gateway::LoginAsync(
            gw, conn_id, payload, shard_key,
            [sink, conn_id, flow_gen, needs_flow](bool ok, std::string out,
                                                  gameproto::GatewayLoginRoute route) {
                FinishGatewayAuth(GatewayAuthKind::Login, ok, std::move(out), std::move(route),
                                  sink, conn_id, flow_gen, needs_flow);
            });
    } else if ((peek.has_register_() || peek.has_account_login() || peek.has_list_characters() || peek.has_create_character() || peek.has_delete_character())) {
        started = gateway::RegisterAsync(
            payload, shard_key,
            [sink, conn_id, flow_gen, needs_flow](bool ok, std::string out,
                                                  gameproto::GatewayLoginRoute route) {
                FinishGatewayAuth(GatewayAuthKind::Register, ok, std::move(out), std::move(route),
                                  sink, conn_id, flow_gen, needs_flow);
            });
    } else if (peek.has_reconnect()) {
        started = gateway::ReconnectAsync(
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
        OpsMetrics::Instance().IncQueueOverload();
        SendPublicErr(tcp_sink, conn->id(), peek.seq(), gameproto::kErrOverloaded,
                      "queue overloaded");
    }
    return true;
}

}  // namespace game_tcp_gateway_internal
