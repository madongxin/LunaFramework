#pragma once

/**
 * @file GatewayLogoutPolicy.h
 * @brief Logout 结果判定：编码成功 ≠ Session 离线 ≠ Logic/AOI 清理
 *
 * LogoutAuthoritativeOk 要求 session_ok && logic_ok；仅权威成功时清绑定。
 */

namespace gameproto {

/** Logout 三类结果：编码成功 ≠ Session 离线 ≠ Logic/AOI 清理成功。 */
struct GatewayLogoutResult {
    /** 客户端登出响应帧是否已成功编码（仅表示有包可回，不代表登出生效）。 */
    bool encoded = false;
    /** SessionService.LogoutV2 是否权威成功。 */
    bool session_ok = false;
    /** GameLogic.UnbindPlayer（逻辑态与 AOI 清理）是否成功。 */
    bool logic_ok = false;
    /** 是否应清除 Gateway 本地连接绑定（仅在 session_ok && logic_ok 时置 true）。 */
    bool clear_bind = false;
};

/** Session 与 Logic/AOI 均成功才算权威登出成功。 */
inline bool LogoutAuthoritativeOk(const GatewayLogoutResult &r) {
    return r.session_ok && r.logic_ok;
}

/** 仅权威成功时清除 Gateway 本地绑定。 */
inline bool LogoutShouldClearBind(const GatewayLogoutResult &r) { return LogoutAuthoritativeOk(r); }

}  // namespace gameproto
