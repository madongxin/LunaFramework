#pragma once

/**
 * @file GatewayAuthClients.h
 * @brief Gateway 持有的 Auth/Session/GameLogic Channel 快照。
 *
 * Init 造一份新快照再整份替换。CurrentSnapshot 无锁读到某一版，RPC 期间不要假设下一读还是同一份。
 * 空地址或 Init 失败保留上一份，避免把已经可用的 Channel 清掉。
 */
#include "RpcChannelSnapshot.h"
#include "auth.pb.h"
#include "gamelogic_rpc.pb.h"
#include "session.pb.h"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace brpc {
class Channel;
}

/**
 * @brief Gateway 侧下游 RPC 客户端单例：封装 Auth / Session / GameLogic 的 bRPC Channel 快照。
 *
 * 设计要点：
 * - AuthService 与 SessionService 共用同一份 `session` Channel（共用 `session` 进程，proto 独立）。
 * - GameLogic 按 `logic_instance_id` 精确查表路由，未知 ID 严格 fail-closed，绝不回退默认节点。
 * - 所有 Channel 更新均通过原子替换 `RpcChannelSnapshot` 完成，保证高并发读无锁且在途 RPC 不悬空。
 */
class GatewayAuthClients {
public:
    /** 获取进程级唯一单例。 */
    static GatewayAuthClients &Instance();

    // ---- Channel 初始化与快照管理 ----

    /**
     * 使用单个地址、逗号分隔地址串或 `list://...` URL 初始化 Auth/Session Channel。
     * @param session_addr_or_csv Session 服务地址串。
     * @param timeout_ms 单次 RPC 默认超时时间（毫秒）。
     * @return 初始化成功或保留原有效快照时返回 true。
     */
    bool InitAuthSession(const std::string &session_addr_or_csv, int timeout_ms = 3000);

    /**
     * 使用多节点地址列表初始化 Auth/Session Channel，并原子发布新快照（保留现有 Logic Channel）。
     * 列表为空或 bRPC Channel 初始化失败时保留上一版快照。
     */
    bool InitAuthSession(const std::vector<std::string> &session_addrs, int timeout_ms = 3000);

    /** 当前快照中 Session 后端节点数量（用于应用层多 peer 故障重试上限）。 */
    size_t session_peer_count() const;

    /**
     * 初始化/热更新 GameLogic Channel 映射表，并原子发布新快照（保留现有 Session Channel）。
     * 对相同 `logic_id + addr` 的既有 Channel 直接复用，避免重建连接；任意节点初始化失败则整批放弃发布。
     * @param logic_addrs 各 GameLogic 节点的 bRPC 地址列表。
     * @param logic_ids 与地址一一对应的 `logic_instance_id`；缺失项默认回退为 `gl-<i>`。
     * @param timeout_ms 单次 RPC 默认超时时间（毫秒）。
     */
    bool InitLogicChannels(const std::vector<std::string> &logic_addrs,
                           const std::vector<std::string> &logic_ids, int timeout_ms = 3000);

    /** Auth/Session Channel 是否已就绪（快照非空且 session channel 有效）。 */
    bool ready() const;

    /** 无锁 acquire 读取当前不可变 Channel 快照，调用方持有期间旧 Channel 不会被析构。 */
    std::shared_ptr<const RpcChannelSnapshot> CurrentSnapshot() const;

    /** 按 logic_instance_id 查找对应 Channel；空 ID 或未注册 ID 返回 nullptr（fail-closed）。 */
    std::shared_ptr<brpc::Channel> SharedLogicChannel(const std::string &id) const;

    /** 当前配置的默认 RPC 超时时间（毫秒）。 */
    int timeout_ms() const { return timeout_ms_.load(std::memory_order_relaxed); }

    // ---- 兼容门面（推荐新代码直接使用 GatewayAuthClient / GatewaySessionClient /
    //      GatewaySceneClient / GatewayLogicClient） ----

    // ---- AuthService RPC（由 session 进程承载，独立 proto；不创建 Session） ----

    /** 账号登录鉴权（密码校验与发 Token；多 peer 场景按节点数应用层重试）。 */
    bool AuthLogin(const auth::LoginRequest &req, auth::LoginResponse *rsp);
    /** 账号注册（转发 AuthService → GameDB；不创建 Session；支持多 peer 重试）。 */
    bool AuthRegister(const auth::RegisterRequest &req, auth::RegisterResponse *rsp);

    // ---- SessionService 生命周期与幂等 RPC ----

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

    // ---- SessionService 玩家跨服迁移与路由 RPC ----

    /** 开启玩家跨 Logic 迁移事务（锁定源/目标路由与 transfer_id）。 */
    bool BeginPlayerTransfer(const sess::BeginPlayerTransferRequest &req,
                             sess::BeginPlayerTransferResponse *rsp);
    /** 提交玩家跨 Logic 迁移，权威路由切换到目标节点。 */
    bool CommitPlayerTransfer(const sess::CommitPlayerTransferRequest &req,
                              sess::CommitPlayerTransferResponse *rsp);
    /** 中止玩家跨 Logic 迁移，回滚迁移状态。 */
    bool AbortPlayerTransfer(const sess::AbortPlayerTransferRequest &req,
                             sess::AbortPlayerTransferResponse *rsp);
    /** 查询玩家当前的权威 Logic 与地图路由信息。 */
    bool GetPlayerRoute(const sess::GetPlayerRouteRequest &req, sess::GetPlayerRouteResponse *rsp);
    /** 更新玩家路由（注意：本方法同时检查 RPC 成功与 `rsp->ok()`）。 */
    bool UpdatePlayerRoute(const sess::UpdatePlayerRouteRequest &req,
                           sess::UpdatePlayerRouteResponse *rsp);

    // ---- SessionService 场景/分线/副本调度 RPC ----

    /** 解析已有目标场景或按需创建新地图实例（LINE / DUNGEON）。 */
    bool ResolveOrCreateMap(const sess::ResolveOrCreateMapRequest &req,
                            sess::ResolveOrCreateMapResponse *rsp);
    /** 查询指定地图的所有分线及其负载情况。 */
    bool QueryMapLines(const sess::QueryMapLinesRequest &req, sess::QueryMapLinesResponse *rsp);
    /** 创建副本实例并返回承载它的目标 Logic 与 map_instance_id。 */
    bool CreateDungeon(const sess::CreateDungeonRequest &req, sess::CreateDungeonResponse *rsp);
    /** 请求切换分线。 */
    bool SwitchLine(const sess::SwitchLineRequest &req, sess::SwitchLineResponse *rsp);
    /** 场景满员时将玩家加入目标地图排队队列。 */
    bool EnqueueMap(const sess::EnqueueMapRequest &req, sess::EnqueueMapResponse *rsp);

    // ---- GameLogicService 定向 RPC（均按 logic_instance_id 精确路由） ----

    /**
     * 将玩家绑定到指定 GameLogic 实例。
     * 传输层失败时内置最多 4 次退避重试（间隔 250ms）；业务拒绝则立即返回 false。
     */
    bool BindPlayer(const std::string &logic_instance_id, const glrpc::BindPlayerRequest &req,
                    glrpc::BindPlayerResponse *rsp);
    /** 同步解绑指定 GameLogic 上的玩家（清理在线态与 AOI）。 */
    bool UnbindPlayer(const std::string &logic_instance_id, const glrpc::UnbindPlayerRequest &req,
                      glrpc::UnbindPlayerResponse *rsp);
    /** 异步 UnbindPlayer：不阻塞调用线程；失败仅记日志 */
    void UnbindPlayerAsync(const std::string &logic_instance_id,
                           const glrpc::UnbindPlayerRequest &req);
    /** 跨服迁移前冻结源 GameLogic 上的玩家状态（同时校验 RPC 与 `rsp->ok()`）。 */
    bool FreezePlayer(const std::string &logic_instance_id, const glrpc::FreezePlayerRequest &req,
                      glrpc::FreezePlayerResponse *rsp);
    /** 从源 GameLogic 导出玩家运行时快照（同时校验 RPC 与 `rsp->ok()`）。 */
    bool ExportPlayerSnapshot(const std::string &logic_instance_id,
                              const glrpc::ExportPlayerSnapshotRequest &req,
                              glrpc::ExportPlayerSnapshotResponse *rsp);
    /** 向目标 GameLogic 导入玩家快照（同时校验 RPC 与 `rsp->ok()`）。 */
    bool ImportPlayerSnapshot(const std::string &logic_instance_id,
                              const glrpc::ImportPlayerSnapshotRequest &req,
                              glrpc::ImportPlayerSnapshotResponse *rsp);
    /** 向指定 GameLogic 转发已鉴权玩家的正式业务命令（ClientCommand → CommandResult）。 */
    bool Dispatch(const std::string &logic_instance_id, const glrpc::ClientCommand &req,
                  glrpc::CommandResult *rsp);

private:
    GatewayAuthClients() = default;
    /** 递增版本号并 release 语义原子发布新快照。 */
    void Publish(std::shared_ptr<RpcChannelSnapshot> next);

    /** 当前生效的不可变 Channel 快照（通过 atomic_load/atomic_store 无锁访问）。 */
    std::shared_ptr<const RpcChannelSnapshot> snap_{std::make_shared<RpcChannelSnapshot>()};
    /** 单调递增的快照发布版本号。 */
    std::atomic<uint64_t> version_{0};
    /** 默认 RPC 超时时间（毫秒），由 InitAuthSession / InitLogicChannels 更新。 */
    std::atomic<int> timeout_ms_{3000};
};
