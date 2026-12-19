/**
 * @file GatewayAuthPolicy.cpp
 * @brief Gateway 预鉴权白名单与自有鉴权载荷判定实现。
 *
 * 架构不变量：Login / Register 等携带账号密码或凭证的请求必须止步于 Gateway → AuthService，
 * 绝不允许作为普通业务指令透传给 GameLogic。
 */

#include "GatewayAuthPolicy.h"

#include "game.pb.h"

namespace gameproto {

/**
 * 判定载荷是否属于 Gateway 自行编排的鉴权/会话控制请求（Login/Logout/Reconnect/Register）。
 * 这些帧不得作为普通业务指令透传给 GameLogic；反序列化失败按 false 处理。
 */
bool IsGatewayOwnedAuthPayload(const std::string &payload) {
    game::GameRequest req;
    if (!req.ParseFromString(payload))
        return false;
    return req.has_account_login() || req.has_list_characters() || req.has_create_character() ||
           req.has_delete_character() || req.body_case() == game::GameRequest::kLogin ||
           req.body_case() == game::GameRequest::kLogout ||
           req.body_case() == game::GameRequest::kReconnect ||
           req.body_case() == game::GameRequest::kRegister;
}

/**
 * 判定未绑定（未登录）连接是否允许发送该帧。
 * 仅放行登录/注册/重连以及连接握手与保活（ClientHello / Heartbeat）；其余一律拒绝。
 */
bool IsPreAuthWhitelistPayload(const std::string &payload) {
    game::GameRequest req;
    if (!req.ParseFromString(payload))
        return false;
    switch (req.body_case()) {
    case game::GameRequest::kLogin:
    case game::GameRequest::kAccountLogin:
    case game::GameRequest::kListCharacters:
    case game::GameRequest::kCreateCharacter:
    case game::GameRequest::kDeleteCharacter:
    case game::GameRequest::kRegister:
    case game::GameRequest::kReconnect:
    case game::GameRequest::kClientHello:
    case game::GameRequest::kHeartbeat:
        return true;
    default:
        return false;
    }
}

}  // namespace gameproto
