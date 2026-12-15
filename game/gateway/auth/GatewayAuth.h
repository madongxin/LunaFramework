#pragma once

/**
 * @file GatewayAuth.h
 * @brief Gateway 接入鉴权与会话生命周期入口：登录、注册、重连、登出与断线补偿。
 *
 * 链路：Auth.Login → Session.AcquireSession → GameLogic.BindPlayer（密码绝不进入 GameLogic）。
 * 命名约定：
 * - 不带 Async 后缀为同步阻塞执行（供单测或工作线程内部调用）；
 * - 带 Async 后缀为异步入口：占住玩家串行槽后投递至 RpcWorkerPool，返回 true 仅表示已受理。
 * 实现按流程分文件：GatewayLogin.cpp / GatewayReconnect.cpp / GatewayLogout.cpp。
 */
#include "GatewayAuthPolicy.h"
#include "GatewayLoginRoute.h"
#include "GatewayLogoutPolicy.h"

#include <cstdint>
#include <functional>
#include <string>

namespace gateway {

/**
 * 异步登录/注册/重连完成回调。
 * @param ok 流程是否权威成功（失败时 `response_frame` 仍可能包含面向客户端的公开错误帧）。
 * @param response_frame 已编码完成的客户端响应帧（含长度前缀）。
 * @param route 登录或重连成功时携带的粘性路由与可靠 Push 补发上下文。
 */
using AuthDone =
    std::function<void(bool ok, std::string response_frame, gameproto::GatewayLoginRoute route)>;

/**
 * 同步登录：Auth.Login → Session.AcquireSession → GameLogic.BindPlayer。
 * Auth 失败不创建 Session；Bind 失败回滚 Session。会阻塞调用线程；生产路径请用 LoginAsync。
 */
bool Login(const std::string &gateway_instance_id, uint64_t connection_id,
           const std::string &request_payload, std::string *response_frame,
           gameproto::GatewayLoginRoute *route_out);

/**
 * 异步登录：投递到 RpcWorkerPool 执行，完成后直接回调 done。
 * 过载或队列满时返回 false；返回 true 仅表示已受理。
 */
bool LoginAsync(const std::string &gateway_instance_id, uint64_t connection_id,
                const std::string &request_payload, uint64_t shard_key, AuthDone done);

/** 同步注册：Gateway → AuthService.Register → GameDB（不创建 Session）。 */
bool Register(const std::string &request_payload, std::string *response_frame);

/** 异步注册；语义同 Register，投递到 RpcWorkerPool 执行。 */
bool RegisterAsync(const std::string &request_payload, uint64_t shard_key, AuthDone done);

/** 同步重连：PrepareReconnect → BindPlayer → CommitReconnect，写出完整路由。 */
bool Reconnect(const std::string &gateway_instance_id, uint64_t connection_id,
               const std::string &request_payload, std::string *response_frame,
               gameproto::GatewayLoginRoute *route_out);

/** 异步重连；投递到 RpcWorkerPool 执行，过载返回 false。 */
bool ReconnectAsync(const std::string &gateway_instance_id, uint64_t connection_id,
                    const std::string &request_payload, uint64_t shard_key, AuthDone done);

/**
 * 同步登出：先解绑 GameLogic，再销毁 Session。
 * result 可选，供 GatewayLogoutPolicy 判定是否清理本机绑定。
 */
bool Logout(const std::string &gateway_instance_id, uint64_t connection_id,
            const std::string &request_payload, std::string *response_frame,
            gameproto::GatewayLogoutResult *result = nullptr);

/**
 * Bind 成功但连接/代次已失效时的幂等 Session 补偿（MarkDisconnected，保留宽限期）。
 * 不等于 Logout。
 */
void CompensateSession(uint64_t player_id, const std::string &session_id,
                       const std::string &fence_token, uint64_t generation);

}  // namespace gateway
