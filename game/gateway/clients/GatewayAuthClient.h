#pragma once

/**
 * @file GatewayAuthClient.h
 * @brief Gateway 侧 AuthService RPC 客户端（账号认证与注册，不触碰 Session 或 GameLogic）。
 *
 * 底层复用 GatewayRpcChannels 维护的 RCU Session/Auth Channel 快照（同进程部署、proto 独立）。
 * 未来若将 AuthService 拆成独立进程，只需调整本客户端使用的 Channel，无需改动上层编排逻辑。
 */
#include "auth.pb.h"

/** Gateway -> AuthService 客户端单例（仅承载账号凭证类 RPC）。 */
class GatewayAuthClient {
public:
    static GatewayAuthClient &Instance();

    /** 底层 Auth/Session Channel 是否已就绪。 */
    bool ready() const;

    /** 账号登录鉴权（密码校验与签发 Token；不创建在线 Session；多 peer 场景按节点数应用层重试）。 */
    bool Login(const auth::LoginRequest &req, auth::LoginResponse *rsp);

    /** 账号注册（经 AuthService 落 GameDB；不创建在线 Session；支持多 peer 应用层重试）。 */
    bool Register(const auth::RegisterRequest &req, auth::RegisterResponse *rsp);

    bool Characters(const game::GameRequest &req, game::GameResponse *rsp);

private:
    GatewayAuthClient() = default;
};
