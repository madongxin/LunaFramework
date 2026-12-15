/**
 * @file GatewayLogout.cpp
 * @brief 主动登出先解绑 Logic，再销毁 Session，最后判定是否清理本机绑定。
 */
#include "GatewayAuth.h"

#include "GatewayAuthInternal.h"
#include "GatewayLogicClient.h"
#include "GatewaySessionClient.h"
#include "Logging.h"
#include "SessionRpcClient.h"
#include "GatewayConnRegistry.h"
#include "GatewayLogoutPolicy.h"

namespace gateway {

using gameproto::EncodeGatewayAuthResponse;
using gameproto::GatewayLogoutResult;
using gameproto::LogoutAuthoritativeOk;
namespace {

/**
 * @brief 登出第一步：向玩家当前绑定的 GameLogic 发起 UnbindPlayer（reason="logout"）。
 *
 * Logic 端会串行清理绑定表、广播 AOI LEAVE、释放地图占位并落库安全点与背包；
 * 若尚未绑定任何 GameLogic 则直接视为成功，进入后续 Session 登出。
 */
bool LogoutUnbindLogic(const GatewayConnRegistry::Bind &bind, uint64_t player_id,
                       const std::string &session_id, const std::string &fence,
                       const std::string &gateway_instance_id, game::GameResponse *rsp) {
    if (bind.gamelogic_instance_id.empty())
        return true;
    if (!GatewaySessionClient::Instance().ready()) {
        rsp->set_ok(false);
        rsp->set_error_code("ERR_DEPENDENCY_UNAVAILABLE");
        rsp->set_message("logic client not ready");
        auto *body = rsp->mutable_logout();
        body->set_ok(false);
        body->set_message("logic client not ready");
        LOG_WARN << "Logout logic unavailable player=" << player_id << " gw=" << gateway_instance_id
                 << " logic=" << bind.gamelogic_instance_id;
        return false;
    }
    glrpc::UnbindPlayerRequest ureq;
    ureq.set_player_id(player_id);
    ureq.set_session_id(session_id);
    ureq.set_fence_token(fence);
    ureq.set_reason("logout");
    ureq.set_idempotency_key(session_id + ":unbind");
    glrpc::UnbindPlayerResponse ursp;
    const bool rpc_ok =
        GatewayLogicClient::Instance().UnbindPlayer(bind.gamelogic_instance_id, ureq, &ursp);
    if (!(rpc_ok && ursp.ok())) {
        rsp->set_ok(false);
        rsp->set_error_code("ERR_INTERNAL");
        rsp->set_message(ursp.message().empty() ? "unbind failed" : ursp.message());
        auto *body = rsp->mutable_logout();
        body->set_ok(false);
        body->set_message(rsp->message());
        LOG_WARN << "Logout unbind failed player=" << player_id
                 << " logic=" << bind.gamelogic_instance_id << " map=" << bind.map_instance_id
                 << " rpc=" << rpc_ok << " msg=" << ursp.message();
        return false;
    }
    return true;
}

/**
 * @brief 登出第二步：调用 SessionService 销毁 Redis 中的权威会话（非宽限断线）。
 *
 * 优先走 LogoutV2；若 GatewaySessionClient 未就绪则回落到旧版 SessionRpcClient::Logout。
 */
bool LogoutSession(uint64_t player_id, const std::string &session_id, const std::string &fence,
                   game::LogoutRsp *body) {
    body->set_ok(false);
    if (GatewaySessionClient::Instance().ready()) {
        sess::LogoutRequest lreq;
        lreq.set_player_id(player_id);
        lreq.set_session_id(session_id);
        lreq.set_fence_token(fence);
        sess::LogoutResponse lrsp;
        const bool rpc_ok = GatewaySessionClient::Instance().LogoutV2(lreq, &lrsp);
        const bool ok = rpc_ok && lrsp.ok();
        body->set_ok(ok);
        body->set_message(lrsp.message().empty() ? (ok ? "logout ok" : "logout failed")
                                                 : lrsp.message());
        return ok;
    }
    if (SessionRpcClient::Instance().ready()) {
        game::LogoutReq legacy;
        legacy.set_player_id(player_id);
        legacy.set_token(fence);
        SessionRpcClient::Instance().Logout(legacy, body);
        return body->ok();
    }
    body->set_message("session client not ready");
    return false;
}

}  // namespace

/**
 * @brief Gateway 侧同步主动登出编排（在 PlayerSerialQueue 按玩家串行调用）。
 *
 * 严格顺序与安全约束：
 *   1. 身份完全以 GatewayConnRegistry 本机连接表为准，忽略客户端自报的 player_id/session/fence；
 *   2. 先向 GameLogic 发 UnbindPlayer(reason="logout")，确保在途玩法/地图占位/背包安全点先收口；
 *   3. Logic 解绑成功后，再调用 SessionService.LogoutV2 彻底销毁 Redis 会话；
 *   4. 只有当 logic_ok && session_ok（LogoutAuthoritativeOk）同时成立时，result->clear_bind 才为 true，
 *      调用方据此标记该连接已权威下线，防止半失败状态被误判为已登出。
 */
bool Logout(const std::string &gateway_instance_id, uint64_t connection_id,
                              const std::string &request_payload, std::string *response_frame,
                              GatewayLogoutResult *result) {
    (void)gateway_instance_id;
    GatewayLogoutResult local;
    GatewayLogoutResult *out = result ? result : &local;
    *out = GatewayLogoutResult{};

    // 统一收口：编码响应并按 LogoutAuthoritativeOk 策略计算是否允许清理本机绑定。
    auto finish = [&](game::GameResponse &rsp) -> bool {
        out->encoded = EncodeGatewayAuthResponse(rsp, response_frame);
        out->clear_bind = LogoutAuthoritativeOk(*out);
        return out->encoded;
    };

    // ---------- 1. 解包并校验连接的可信身份绑定 ----------
    game::GameRequest req;
    game::GameResponse rsp;
    if (!req.ParseFromString(request_payload) || !req.has_logout()) {
        rsp.set_ok(false);
        rsp.set_error_code("ERR_INVALID_ARGUMENT");
        rsp.set_message("invalid logout");
        auto *body = rsp.mutable_logout();
        body->set_ok(false);
        body->set_message("invalid logout");
        return finish(rsp);
    }
    rsp.set_seq(req.seq());

    GatewayConnRegistry::Bind bind;
    const bool has_bind = GatewayConnRegistry::Instance().FindByConnection(connection_id, &bind);
    if (!has_bind) {
        // 未绑定：可能是重复 Logout。调用方用连接级标记判定幂等。
        rsp.set_ok(false);
        rsp.set_error_code("ERR_UNAUTHENTICATED");
        rsp.set_message("not bound");
        auto *body = rsp.mutable_logout();
        body->set_ok(false);
        body->set_message("not bound");
        return finish(rsp);
    }

    // 已绑定连接：完全忽略客户端自报 player/session/fence。
    const uint64_t player_id = bind.player_id;
    const std::string session_id = bind.session_id;
    const std::string fence = bind.token;

    // ---------- 2. 先解绑 GameLogic（离图、清占位、落库安全点与背包） ----------
    out->logic_ok = true;
    if (!LogoutUnbindLogic(bind, player_id, session_id, fence, gateway_instance_id, &rsp)) {
        out->logic_ok = false;
        return finish(rsp);
    }

    // ---------- 3. 再销毁 Session（Redis 删会话并移出在线集） ----------
    game::LogoutRsp body;
    out->session_ok = LogoutSession(player_id, session_id, fence, &body);
    rsp.mutable_logout()->CopyFrom(body);
    if (!out->session_ok) {
        rsp.set_ok(false);
        rsp.set_error_code("ERR_DEPENDENCY_UNAVAILABLE");
        rsp.set_message(body.message().empty() ? "session logout failed" : body.message());
        LOG_WARN << "Logout session failed player=" << player_id
                 << " logic=" << bind.gamelogic_instance_id << " map=" << bind.map_instance_id
                 << " msg=" << body.message();
        return finish(rsp);
    }

    // ---------- 4. 双方均成功，回包并置 clear_bind=true ----------
    rsp.set_ok(true);
    rsp.set_error_code("OK");
    rsp.set_message(body.message());
    LOG_INFO << "Gateway logout orchestrated player=" << player_id
             << " logic=" << bind.gamelogic_instance_id << " map=" << bind.map_instance_id
             << " conn=" << connection_id;
    return finish(rsp);
}

}  // namespace gateway
