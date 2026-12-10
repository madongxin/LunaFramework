#pragma once

/**
 * @file GatewaySessionClient.h
 * @brief Gateway 侧 SessionService 会话生命周期 RPC 客户端。
 *
 * 仅覆盖在线会话态（Acquire / Reconnect 两阶段 / MarkDisconnected / Logout / 顶号补偿与通知），
 * 与账号鉴权（GatewayAuthClient）、场景分线与迁移路由（GatewaySceneClient）解耦。
 */
#include "session.pb.h"

/** Gateway -> SessionService 会话生命周期客户端单例。 */
class GatewaySessionClient {
public:
    static GatewaySessionClient &Instance();

    /** 底层 Session Channel 是否已就绪。 */
    bool ready() const;

    /** 抢占/创建玩家在线会话（返回 session_id / fence_token / generation；靠 operation_id 保证多 peer 重试幂等）。 */
    bool AcquireSession(const sess::AcquireSessionRequest &req, sess::AcquireSessionResponse *rsp);
    /** 一步式断线重连（支持多 peer 重试）。 */
    bool ReconnectV2(const sess::ReconnectRequest &req, sess::ReconnectResponse *rsp);
    /** 两阶段重连第一阶段：预占重连槽位（支持多 peer 重试）。 */
    bool PrepareReconnect(const sess::PrepareReconnectRequest &req,
                          sess::PrepareReconnectResponse *rsp);
    /** 两阶段重连第二阶段：提交重连并切换在线绑定（支持多 peer 重试）。 */
    bool CommitReconnect(const sess::CommitReconnectRequest &req,
                         sess::CommitReconnectResponse *rsp);
    /** 两阶段重连回滚：放弃未提交的重连预占（单次 RPC）。 */
    bool AbortReconnect(const sess::AbortReconnectRequest &req, sess::AbortReconnectResponse *rsp);
    /** 标记会话断线进入宽限期（MarkDisconnected ≠ Logout；单次 RPC）。 */
    bool MarkDisconnectedV2(const sess::MarkDisconnectedRequest &req,
                            sess::MarkDisconnectedResponse *rsp);
    /** 按 operation_id 查询会话变更操作状态（用于超时后的状态核验与恢复）。 */
    bool GetSessionOperation(const sess::GetSessionOperationRequest &req,
                             sess::GetSessionOperationResponse *rsp);
    /** 权威登出：按 fence/generation 校验并清理在线会话（单次 RPC）。 */
    bool LogoutV2(const sess::LogoutRequest &req, sess::LogoutResponse *rsp);
    /** 顶号登录 BindPlayer 失败后的补偿：恢复被顶掉的上一任会话。 */
    bool RestorePreviousSession(const sess::RestorePreviousSessionRequest &req,
                                sess::RestorePreviousSessionResponse *rsp);
    /** 通知 Session 服务旧会话已被新连接顶替（触发旧端踢下线等联动）。 */
    bool NotifySessionReplaced(const sess::NotifySessionReplacedRequest &req,
                               sess::NotifySessionReplacedResponse *rsp);

private:
    GatewaySessionClient() = default;
};
