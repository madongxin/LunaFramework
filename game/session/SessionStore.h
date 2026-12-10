#pragma once

/**
 * @file SessionStore.h
 * @brief 玩家会话在 Redis 中的权威存储（连接池 + Lua CAS）
 *
 * 职责边界（与 Auth 分离）：
 * - AuthService：账号校验、access_token（另一套 Redis key）；**不**创建 Session。
 * - SessionStore / SessionService：AcquireSession 后的 fence / ONLINE / DISCONNECTED、
 *   Logic 路由、断线宽限、踢号、切线 transfer。Gateway 登录链是
 *   Auth.Login → Session.AcquireSession → GameLogic.BindPlayer。
 *
 * 状态机（Redis hash 字段 state）：
 *   Offline →（Acquire/Login）→ Online
 *   Online  →（TCP 断）→ Disconnected（宽限 grace_sec，可 Reconnect）
 *   Disconnected →（宽限到期 / ExpireDue*）→ 删 Session（≠ Logout 语义上的主动下线）
 *   Online  →（Logout / Kick 清会话）→ Offline
 *   MarkDisconnected ≠ Logout：前者保留会话等重连；后者主动销会话。
 *
 * 关键字段：fence_token（业务写权限）、generation（踢号/旧连接忽略）、
 * gamelogic_instance_id / map_* / route_version（权威路由，fence CAS 更新）。
 * 配置：config/redis.cnf；权威并发靠 Redis Lua；cfg_mu_ 只保护进程内配置。
 */

#include "Status.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace game {
class LoginReq;
class LoginRsp;
class ReconnectReq;
class ReconnectRsp;
class ValidateSessionReq;
class ValidateSessionRsp;
class CheckOnlineReq;
class CheckOnlineRsp;
class LogoutReq;
class LogoutRsp;
}

/** 会话状态（Redis 字段 state） */
enum class SessionState {
    Offline = 0,
    Online = 1,
    Disconnected = 2,  // 断线宽限中，可带 ticket/fence 重连
    Closing = 3,
};

/** 一条玩家会话在 Redis 中的镜像（HGETALL session:{player_id}） */
struct SessionRecord {
    std::string token;  // fence_token
    std::string session_id;
    uint32_t server_id = 0;
    int64_t login_time_sec = 0;
    std::string device_id;
    SessionState state = SessionState::Offline;
    std::string gateway_id;
    uint64_t connection_id = 0;
    uint64_t generation = 0;
    int64_t disconnect_deadline_sec = 0;  // DISCONNECTED 宽限截止（unix 秒）
    std::string gamelogic_instance_id;
    uint64_t map_instance_id = 0;
    uint64_t map_owner_epoch = 0;
    uint64_t route_version = 0;
};

/** Gateway → Session.AcquireSession 入参（正式登录创建/顶号会话） */
struct AcquireSessionInput {
    uint64_t account_id = 0;
    uint64_t player_id = 0;
    std::string device_id;
    uint32_t server_id = 0;
    uint32_t ttl_sec = 0;  // 0=用配置 default_ttl_sec_
    bool kick_other_device = true;
    std::string gateway_instance_id;
    std::string preferred_gamelogic_instance_id;
    /** 非空时 Redis 幂等：同 operation_id 重试返回同一 Session/fence */
    std::string operation_id;
};

enum class SessionOpStatus {
    NotFound = 0,
    Pending = 1,
    Done = 2,
};

/** Gateway ReconnectV2 入参（含可选 operation_id 幂等） */
struct ReconnectSessionInput {
    uint64_t player_id = 0;
    std::string session_id;
    std::string reconnect_ticket;
    std::string gateway_instance_id;
    uint64_t last_server_seq = 0;
    std::string operation_id;
};

/**
 * @brief AcquireSession / ReconnectSession / PrepareReconnect / CommitReconnect 共用的权威会话出参。
 *
 * 分为三组字段：
 * 1. 调用结果（`ok` / `message` / `error_code`）：标识操作是否成功以及标准错误码。
 * 2. 新会话与权威路由（`session_id` / `fence_token` / `generation` / `gamelogic_instance_id` 等）：
 *    由 SessionStore 在 Redis 原子签发，用于 Gateway 绑定连接、转发 GameLogic 以及持久化幂等缓存。
 * 3. 被顶替的旧会话快照（`kicked_previous` 与 `previous_*`）：
 *    仅在顶号登录或重连切换连接时填充，用于两类用途：
 *    - 若后续 `GameLogic.BindPlayer` 成功：Gateway/Session 据此定向踢下线旧连接；
 *    - 若后续 `GameLogic.BindPlayer` 失败：通过 `RestorePreviousSession` 原样恢复被顶掉的旧会话。
 */
struct AcquireSessionResult {
    // ---- 1. 执行状态 ----

    /** 本次 Acquire/Reconnect 操作是否权威成功。 */
    bool ok = false;
    /** 人类可读的结果描述或失败原因（供日志与调试）。 */
    std::string message;
    /** 稳定业务错误码（如 `ERR_SESSION_CONFLICT`、`ERR_SESSION_EXPIRED` 等；成功时为空或 OK）。 */
    std::string error_code;

    // ---- 2. 新签发的会话身份与粘性路由 ----

    /** 新分配（或重连沿用）的会话唯一标识，作为 PushBatch 投递与重连校验主键。 */
    std::string session_id;
    /** 防脑裂租约令牌（fence token），后续写 Session 与 GameLogic.BindPlayer/Dispatch 均需校验匹配。 */
    std::string fence_token;
    /** 单调递增的会话代次，用于区分顶号或重连前后的新旧连接，防迟到消息/旧连接误操作。 */
    uint64_t generation = 0;
    /** SessionStore 为该玩家分配（或沿用）的权威 GameLogic 实例 ID。 */
    std::string gamelogic_instance_id;
    /** 玩家当前绑定的场景实例 ID（0 表示尚未进入具体地图或需由 Gateway 重新选图）。 */
    uint64_t map_instance_id = 0;
    /** 场景归属代次，防止跨服切图或地图实例重建后的陈旧路由生效。 */
    uint64_t map_owner_epoch = 0;
    /** 权威路由版本号（切图/跨 Logic 迁移时递增，用于 `GatewayConnRegistry::ApplyRoute` 防乱序回写）。 */
    uint64_t route_version = 0;
    /** 是否顶掉了该玩家此前仍处于活跃/宽限态的旧会话（true 时 `previous_*` 字段有效）。 */
    bool kicked_previous = false;
    /** 本次会话建立的 Unix 秒级登录时间戳。 */
    int64_t login_time_sec = 0;
    /** 玩家所属区服 ID。 */
    uint32_t server_id = 0;

    // ---- 3. 被顶替旧会话快照（kicked_previous == true 或 CommitReconnect 换连时填充） ----

    /** 旧会话所在的 Gateway 实例 ID，用于定向下发 `KickConnection`（不广播）。 */
    std::string previous_gateway_instance_id;
    /** 被顶替旧会话的 session_id。 */
    std::string previous_session_id;
    /** 被顶替旧会话的 generation（踢人时精确匹配，防误踢新连接）。 */
    uint64_t previous_generation = 0;
    /** 旧会话绑定的 TCP connection_id（CommitReconnect 场景下用于判别是否同连接，避免自踢）。 */
    uint64_t previous_connection_id = 0;
    /** 被顶替旧会话的 fence_token（Bind 失败走 `RestorePreviousSession` 回滚时用于恢复）。 */
    std::string previous_fence_token;
    /** 被顶替旧会话的设备标识（用于回滚恢复及审计）。 */
    std::string previous_device_id;
    /** 被顶替旧会话此前所在的 GameLogic 实例 ID（跨节点顶号或回滚恢复时使用）。 */
    std::string previous_gamelogic_instance_id;
    /** 被顶替旧会话所在的场景实例 ID（用于回滚恢复）。 */
    uint64_t previous_map_instance_id = 0;
    /** 被顶替旧会话的场景归属代次（用于回滚恢复）。 */
    uint64_t previous_map_owner_epoch = 0;
    /** 被顶替旧会话的路由版本号（用于回滚恢复）。 */
    uint64_t previous_route_version = 0;
    /** 被顶替旧会话所属区服 ID（用于回滚恢复）。 */
    uint32_t previous_server_id = 0;
    /** 被顶替旧会话的原始登录时间戳（Unix 秒，用于回滚恢复）。 */
    int64_t previous_login_time_sec = 0;
};

/**
 * 进程内单例：所有正式会话读写经此入口（Gateway/SessionService/Logic 共享语义）。
 * Available()==false 时 Formal 应 fail-closed，禁止静默降级到无会话。
 */
/** 踢人（Kick）操作结果：含新 generation 及被踢旧连接的 Gateway/Session/token 信息。 */
    struct KickResult {
        bool ok = false;
        std::string message;
        std::string error_code;
        uint64_t new_generation = 0;
        uint64_t old_generation = 0;
        std::string old_gateway_id;
        std::string old_session_id;
        std::string old_token;
    };
/** 跨 Logic 切线/迁移 BeginPlayerTransfer 入参。 */
    struct TransferBeginIn {
        uint64_t player_id = 0;
        std::string fence_token;
        uint64_t expected_route_version = 0;
        std::string from_logic;
        std::string to_logic;
        uint64_t map_instance_id = 0;
        uint64_t map_owner_epoch = 0;
        std::string transfer_id;
        std::string gateway_instance_id;
    };
/** 跨 Logic 切线/迁移 BeginPlayerTransfer 出参。 */
    struct TransferBeginOut {
        bool ok = false;
        std::string message;
        std::string error_code;
        std::string transfer_id;
        uint64_t route_version = 0;
        std::string route_state;
    };
/** 跨 Logic 切线/迁移 CommitPlayerTransfer 入参。 */
    struct TransferCommitIn {
        uint64_t player_id = 0;
        std::string fence_token;
        std::string transfer_id;
        std::string to_logic;
        uint64_t map_instance_id = 0;
        uint64_t map_owner_epoch = 0;
        std::string gateway_instance_id;
    };
/** 跨 Logic 切线/迁移 CommitPlayerTransfer 出参（含提交后权威路由与版本号）。 */
    struct TransferCommitOut {
        bool ok = false;
        std::string message;
        std::string error_code;
        uint64_t route_version = 0;
        std::string gamelogic_instance_id;
        uint64_t map_instance_id = 0;
        uint64_t map_owner_epoch = 0;
        std::string route_state;
    };
/** 内部定向推送目标（含 gateway_id / session_id / fence_token / generation，严禁直接下发公网）。 */
    struct OnlinePushTarget {
        uint64_t player_id = 0;
        std::string gateway_id;
        std::string session_id;
        std::string fence_token;
        uint64_t generation = 0;
    };
/** 公网可见的玩家存在感摘要（不含任何敏感凭据）。 */
    struct PublicPresence {
        std::string state = "offline";
        uint64_t map_instance_id = 0;
        std::string gamelogic_instance_id;
        uint64_t map_owner_epoch = 0;
        /** 在线或重连宽限中：本次登录时间。离线为 0，最近在线另见 BatchLastSeen。 */
        int64_t last_online_unix = 0;
    };
/** 玩家上线/下线时的好友存在感扇出回调签名。 */
    using FriendPresenceFn = void (*)(uint64_t player_id, bool online);

/** 调用方实际用到的方法。默认对象仍由 Instance 返回。 */
class ISessionStore {
public:
    virtual ~ISessionStore() = default;
    virtual bool InitFromConfig() = 0;
    virtual bool Available() const = 0;
    virtual const std::string &key_prefix() const = 0;
    virtual void SetLogicInstanceIds(std::vector<std::string> ids, bool publish_snapshot = true) = 0;
    virtual std::vector<std::string> LogicInstanceIds() const = 0;
    virtual bool AcquireSession(const AcquireSessionInput &in, AcquireSessionResult *out) = 0;
    virtual luna::base::Status AcquireSessionStatus(const AcquireSessionInput &in, AcquireSessionResult *out) = 0;
    virtual bool Login(const game::LoginReq &req, game::LoginRsp *rsp) = 0;
    virtual bool Reconnect(const game::ReconnectReq &req, game::ReconnectRsp *rsp) = 0;
    virtual bool Reconnect(const game::ReconnectReq &req, game::ReconnectRsp *rsp,
                   SessionRecord *route_out) = 0;
    virtual bool ReconnectSession(const ReconnectSessionInput &in, AcquireSessionResult *out,
                          SessionRecord *route_out) = 0;
    virtual bool PrepareReconnect(const ReconnectSessionInput &in, AcquireSessionResult *out) = 0;
    virtual bool CommitReconnect(uint64_t player_id, const std::string &operation_id,
                         const std::string &candidate_fence, uint64_t candidate_generation,
                         const std::string &gateway_instance_id, uint64_t connection_id,
                         AcquireSessionResult *out) = 0;
    virtual bool AbortReconnect(uint64_t player_id, const std::string &operation_id,
                        const std::string &candidate_fence) = 0;
    virtual bool GetSessionOperation(const std::string &operation_id, SessionOpStatus *status,
                             std::string *op_kind, AcquireSessionResult *out) = 0;
    virtual bool Validate(const game::ValidateSessionReq &req, game::ValidateSessionRsp *rsp) = 0;
    virtual bool CheckOnline(const game::CheckOnlineReq &req, game::CheckOnlineRsp *rsp) = 0;
    virtual bool Logout(const game::LogoutReq &req, game::LogoutRsp *rsp) = 0;
    virtual bool ValidateToken(uint64_t player_id, const std::string &token, std::string *err) = 0;
    virtual bool IsPlayerOnline(uint64_t player_id) = 0;
    virtual bool BindConnection(uint64_t player_id, const std::string &token, const std::string &gateway_id,
                        uint64_t connection_id) = 0;
    virtual bool MarkDisconnected(uint64_t player_id, const std::string &token, uint64_t generation) = 0;
    virtual size_t ExpireDueDisconnected(size_t limit = 100) = 0;
    virtual size_t ExpireDueTransfers(size_t limit = 100) = 0;
    virtual size_t ReclaimOrphanMapReservations(size_t limit = 64) = 0;
    virtual size_t ReconcileGhostMapOccupancy(size_t limit = 128) = 0;
    virtual size_t ExpireOnlineMissingGatewayClaim(size_t limit = 100) = 0;
    virtual bool Kick(uint64_t player_id, const std::string &reason, std::string *err) = 0;
    virtual bool Kick(uint64_t player_id, const std::string &reason, KickResult *out) = 0;
    virtual bool RestorePreviousSession(uint64_t player_id, const std::string &current_fence,
                                const AcquireSessionResult &previous,
                                const std::string &operation_id, std::string *err) = 0;
    virtual bool UpdatePlayerRoute(uint64_t player_id, const std::string &fence_token,
                           const std::string &gamelogic_instance_id, uint64_t map_instance_id,
                           uint64_t map_owner_epoch, uint64_t route_version,
                           const std::string &gateway_instance_id, const std::string &push_endpoint,
                           uint64_t *route_version_out, std::string *err) = 0;
    virtual bool BeginPlayerTransfer(const TransferBeginIn &in, TransferBeginOut *out) = 0;
    virtual bool CommitPlayerTransfer(const TransferCommitIn &in, TransferCommitOut *out) = 0;
    virtual bool AbortPlayerTransfer(uint64_t player_id, const std::string &fence_token,
                             const std::string &transfer_id, std::string *err,
                             uint64_t *route_version_out) = 0;
    virtual bool GetPlayerRoute(uint64_t player_id, const std::string &fence_token, SessionRecord *out,
                        std::string *route_state, std::string *transfer_id, std::string *err) = 0;
    virtual bool ListOnlinePushTargets(std::vector<OnlinePushTarget> *out, size_t max_n = 256) = 0;
    virtual bool QueryPublicPresence(uint64_t player_id, PublicPresence *out) = 0;
    virtual bool PeekSession(uint64_t player_id, SessionRecord *out) = 0;
    virtual bool GetOnlinePushTarget(uint64_t player_id, OnlinePushTarget *out) = 0;
    virtual int64_t OnlinePlayerCount() = 0;
    virtual bool ConsumeChatQuota(uint64_t player_id, int limit, int window_sec) = 0;
    virtual bool ConsumeNameQueryQuota(uint64_t player_id, int limit, int window_sec) = 0;
    virtual bool ConsumeFriendApplyQuota(uint64_t player_id) = 0;
    virtual uint64_t NextWorldChatMessageId() = 0;
    virtual bool BatchQueryPublicPresence(const std::vector<uint64_t> &player_ids,
                                  std::vector<PublicPresence> *out) = 0;
    virtual bool BatchOnlinePushTargets(const std::vector<uint64_t> &player_ids,
                                std::vector<OnlinePushTarget> *out) = 0;
    virtual bool ReplaceFriendIdCache(uint64_t player_id, const std::vector<uint64_t> &friend_ids) = 0;
    virtual void AddFriendIdCache(uint64_t player_id, uint64_t friend_id) = 0;
    virtual void RemoveFriendIdCache(uint64_t player_id, uint64_t friend_id) = 0;
    virtual bool ListFriendIdsFromCache(uint64_t player_id, std::vector<uint64_t> *out) = 0;
    virtual bool ListBlockedIdsFromCache(uint64_t player_id, std::vector<uint64_t> *out) = 0;
    virtual bool ReplaceBlockCache(uint64_t player_id, const std::vector<uint64_t> &blocked_ids) = 0;
    virtual void InvalidateBlockCache(uint64_t player_id) = 0;
    virtual void RememberLastSeen(uint64_t player_id, int64_t unix_sec) = 0;
    virtual bool BatchLastSeen(const std::vector<uint64_t> &player_ids, std::vector<int64_t> *out) = 0;
    virtual void SetFriendPresenceFn(FriendPresenceFn fn) = 0;
};

class SessionStore final : public ISessionStore {
public:
    using KickResult = ::KickResult;
    using TransferBeginIn = ::TransferBeginIn;
    using TransferBeginOut = ::TransferBeginOut;
    using TransferCommitIn = ::TransferCommitIn;
    using TransferCommitOut = ::TransferCommitOut;
    using OnlinePushTarget = ::OnlinePushTarget;
    using PublicPresence = ::PublicPresence;
    using FriendPresenceFn = ::FriendPresenceFn;

    static SessionStore &Instance();

    /**
     * 读 config/redis.cnf，初始化 RedisPool 与 key_prefix/grace/ttl。
     * 失败则 Available()==false；正式路径不得继续当会话权威。
     */
    bool InitFromConfig() override;
    /** Redis 池与配置是否就绪；false 时所有写路径应拒绝。 */
    bool Available() const override { return available_; }
    /** MarkDisconnected 后允许 Reconnect 的宽限秒数（来自配置）。 */
    int grace_sec() const { return grace_sec_; }
    /** PrepareReconnect 候选 fence 的 Redis TTL。超期未 Commit 视为 Abort。 */
    static constexpr int kReconnectPrepareTtlSec = 10;
    /** BeginPlayerTransfer 后未 Commit/Abort 的最长存活秒数。 */
    static constexpr int kTransferTtlSec = 30;
    /** Redis key 前缀（如 lunaserver:dev:）；Placement/PushReplay 与之对齐。 */
    const std::string &key_prefix() const override { return key_prefix_; }

    /**
     * 配置可分配的 GameLogic instance_id 列表（勿写死端口）。
     * 空列表时 Acquire 失败；publish_snapshot 可推健康 Logic 快照。
     */
    void SetLogicInstanceIds(std::vector<std::string> ids, bool publish_snapshot = true) override;
    /** 当前可分配 Logic 实例列表的拷贝（受 cfg_mu_ 保护）。 */
    std::vector<std::string> LogicInstanceIds() const override;

    // ----- 登录 / 重连 / 下线（核心会话生命周期）-----

    /**
     * 正式路径：创建或顶号会话，分配 fence + Logic 路由。
     * kick_other_device 时旧会话写入 previous_*；operation_id 非空则 Redis 幂等。
     */
    bool AcquireSession(const AcquireSessionInput &in, AcquireSessionResult *out) override;
    /** 旧 bool 接口的适配。不改 AcquireSession 的 Redis 行为。 */
    luna::base::Status AcquireSessionStatus(const AcquireSessionInput &in, AcquireSessionResult *out) override;
    /**
     * 旧 proto Login 封装（内部仍写 Session）。
     * 正式 Gateway 应走 Auth.Login → AcquireSession，勿让客户端直达此路径。
     */
    bool Login(const game::LoginReq &req, game::LoginRsp *rsp) override;
    /**
     * 断线宽限内重连：校验 session_id/ticket，恢复 ONLINE 并换新 fence。
     * 宽限已过或校验失败时 out->ok=false。
     */
    bool Reconnect(const game::ReconnectReq &req, game::ReconnectRsp *rsp) override;
    /** 同上，并额外写出权威路由字段到 *route_out（供 Gateway Bind / 粘性转发）。 */
    bool Reconnect(const game::ReconnectReq &req, game::ReconnectRsp *rsp,
                   SessionRecord *route_out) override;
    /**
     * Gateway ReconnectV2：带 operation_id 幂等的重连。
     * 同 operation_id 重试返回同一 fence/generation，避免双绑。
     */
    bool ReconnectSession(const ReconnectSessionInput &in, AcquireSessionResult *out,
                          SessionRecord *route_out) override;
    /**
     * 两阶段重连：Prepare 写出候选 fence（短 TTL）→ Gateway Bind 成功后再 Commit。
     * 失败或超时应 Abort，避免半开会话。
     */
    bool PrepareReconnect(const ReconnectSessionInput &in, AcquireSessionResult *out) override;
    bool CommitReconnect(uint64_t player_id, const std::string &operation_id,
                         const std::string &candidate_fence, uint64_t candidate_generation,
                         const std::string &gateway_instance_id, uint64_t connection_id,
                         AcquireSessionResult *out) override;
    bool AbortReconnect(uint64_t player_id, const std::string &operation_id,
                        const std::string &candidate_fence) override;
    /** 查询幂等操作结果（超时后结果未知） */
    bool GetSessionOperation(const std::string &operation_id, SessionOpStatus *status,
                             std::string *op_kind, AcquireSessionResult *out) override;
    /** 校验 session_id/token 是否仍有效（调试/旧路径；业务写优先 ValidateToken）。 */
    bool Validate(const game::ValidateSessionReq &req, game::ValidateSessionRsp *rsp) override;
    /** 查询玩家是否 ONLINE（不含 DISCONNECTED 宽限态）。 */
    bool CheckOnline(const game::CheckOnlineReq &req, game::CheckOnlineRsp *rsp) override;
    /** 主动下线：删 Session；与 MarkDisconnected（断线宽限）不同。 */
    bool Logout(const game::LogoutReq &req, game::LogoutRsp *rsp) override;

    /** 仅 ONLINE 且 token 匹配才通过（DISCONNECTED 拒业务写） */
    bool ValidateToken(uint64_t player_id, const std::string &token, std::string *err) override;
    bool IsPlayerOnline(uint64_t player_id) override;

    /** Gateway 在 Login/Reconnect 成功回包后绑定连接 */
    bool BindConnection(uint64_t player_id, const std::string &token, const std::string &gateway_id,
                        uint64_t connection_id) override;
    /**
     * 断线：token+generation 匹配才进入 DISCONNECTED + 宽限期。
     * 旧连接迟到回调因 generation/token 不匹配而忽略。
     * 不等于 Logout。
     */
    bool MarkDisconnected(uint64_t player_id, const std::string &token, uint64_t generation) override;

    // ----- Session 进程定时清理 / 对账（leader 侧调用）-----

    /**
     * 扫描宽限已到期的 DISCONNECTED 会话：删 Session、ReleaseByPlayer、从分线占位摘除。
     * 不等于 Logout；只处理 deadline 已过的断线号。Session 进程定时调用。
     * 只处理 score ≤ now 的成员，单次最多 limit 条。
     */
    size_t ExpireDueDisconnected(size_t limit = 100) override;
    /** 转移记录超过 kTransferTtlSec 未 Commit 时回滚为 ONLINE。 */
    size_t ExpireDueTransfers(size_t limit = 100) override;
    /**
     * 释放没有 ONLINE/DISCONNECTED Session 的地图占位（切线失败、进程被杀留下的幽灵 occupancy）。
     */
    size_t ReclaimOrphanMapReservations(size_t limit = 64) override;
    /** map:occ 对账：非 ONLINE Session 立刻摘除 softcap。 */
    size_t ReconcileGhostMapOccupancy(size_t limit = 128) override;
    /**
     * 集群冷杀/Gateway 宕机后：ONLINE 且 gatewayId 非空，但 `gw_claim:{gw}` 已不存在时，
     * 删 Session、UntrackOnline、ReleaseByPlayer（不等于 Logout，也无重连宽限——对端 Gateway 已死）。
     * Session leader 定时调用；单次最多 limit 条。
     */
    size_t ExpireOnlineMissingGatewayClaim(size_t limit = 100) override;

    /** 顶号/踢人：CAS 抬升 generation 并使旧 fence 失效。 */
    bool Kick(uint64_t player_id, const std::string &reason, std::string *err) override;
    bool Kick(uint64_t player_id, const std::string &reason, KickResult *out) override;

    /**
     * Bind 失败补偿：仅当 Redis 仍是本次 Acquire 的 new fence 时恢复旧会话。
     * previous_fence 为空则删除新会话。operation_id 非空时删除幂等 DONE，允许重试。
     */
    bool RestorePreviousSession(uint64_t player_id, const std::string &current_fence,
                                const AcquireSessionResult &previous,
                                const std::string &operation_id, std::string *err) override;
    bool InvalidateOperation(const std::string &operation_id);

    // ----- 路由 / 切线（GameLogic 权威，fence CAS）-----

    /** 进图/迁移后更新权威路由（fence CAS；route_version 单调） */
    bool UpdatePlayerRoute(uint64_t player_id, const std::string &fence_token,
                           const std::string &gamelogic_instance_id, uint64_t map_instance_id,
                           uint64_t map_owner_epoch, uint64_t route_version,
                           const std::string &gateway_instance_id, const std::string &push_endpoint,
                           uint64_t *route_version_out, std::string *err) override;

    /**
     * 切线/跨 Logic 迁移第一步：CAS 校验 fence+route_version，写入转移记录（短 TTL）。
     * 成功后会话进入迁移态；须在 kTransferTtlSec 内 Commit 或 Abort。
     */
    bool BeginPlayerTransfer(const TransferBeginIn &in, TransferBeginOut *out) override;

    /**
     * 迁移提交：把权威路由切到 to_logic/map/epoch，抬升 route_version，清转移记录。
     * fence/transfer_id 不匹配则失败，避免半切。
     */
    bool CommitPlayerTransfer(const TransferCommitIn &in, TransferCommitOut *out) override;
    /**
     * 迁移回滚：恢复转移前 ONLINE 路由；须仍持有同一 fence 与 transfer_id。
     * *route_version_out 为回滚后的权威版本（可空）。
     */
    bool AbortPlayerTransfer(uint64_t player_id, const std::string &fence_token,
                             const std::string &transfer_id, std::string *err,
                             uint64_t *route_version_out) override;
    /**
     * 带 fence 读权威路由与 route_state/transfer_id。
     * fence 不匹配返回 false（防过期连接读到新路由后乱写）。
     */
    bool GetPlayerRoute(uint64_t player_id, const std::string &fence_token, SessionRecord *out,
                        std::string *route_state, std::string *transfer_id, std::string *err) override;

    // 仅供测试使用
    void SetAfterGraceLoadHookForTest(std::function<void()> hook) {
        grace_after_load_hook_ = std::move(hook);
    }
    /** 用过期本地快照走 CAS；Redis 权威记录可能已被重连更新。 */
    bool ForceExpireGraceFromStaleLocalForTest(uint64_t player_id);

    // ----- 在线态 / 推送目标 / 社交旁路缓存（不把 fence 泄漏给公网）-----


    /** 聊天广播：仅 ONLINE 且有 gateway/session。不返回 token 给公网。 */
    bool ListOnlinePushTargets(std::vector<OnlinePushTarget> *out, size_t max_n = 256) override;
    /** 公网在线态：online | offline | disconnected。无会话视为 offline。 */
    bool QueryPublicOnlineState(uint64_t player_id, std::string *state);

    /** 公网存在感：state + 地图/Logic 摘要 + last_online_unix（离线为 0）。 */
    bool QueryPublicPresence(uint64_t player_id, PublicPresence *out) override;
    /** 内部读会话（含 fence）；不校验 fence。勿把结果泄漏到公网客户端。 */
    bool PeekSession(uint64_t player_id, SessionRecord *out) override;
    /** 单玩家 ONLINE 推送目标；离线或不存在返回 false。 */
    bool GetOnlinePushTarget(uint64_t player_id, OnlinePushTarget *out) override;
    /** Redis `online:players` 对账后的 ONLINE 人数（TTL/幽灵成员会被 SREM）。 */
    int64_t OnlinePlayerCount() override;
    /** 聊天限流：窗口内超限返回 false（Redis 计数）。 */
    bool ConsumeChatQuota(uint64_t player_id, int limit, int window_sec) override;
    /** 按名查询限流（搜人/简介等）。 */
    bool ConsumeNameQueryQuota(uint64_t player_id, int limit, int window_sec) override;
    /** 好友申请限流（固定窗口，配置在实现内）。 */
    bool ConsumeFriendApplyQuota(uint64_t player_id) override;
    /** 世界聊天消息单调 id（Redis INCR）。 */
    uint64_t NextWorldChatMessageId() override;

    /** 批量公网存在感；out 与 player_ids 等长，缺席填 offline。 */
    bool BatchQueryPublicPresence(const std::vector<uint64_t> &player_ids,
                                  std::vector<PublicPresence> *out) override;
    /** 一次 HGETALL 取出仍在线、且带 gateway 的推送目标。presence 不逐个 PeekSession。 */
    bool BatchOnlinePushTargets(const std::vector<uint64_t> &player_ids,
                                std::vector<OnlinePushTarget> *out) override;
    /** 失败时删除 key，避免半截集合被当成完整好友列表。 */
    bool ReplaceFriendIdCache(uint64_t player_id, const std::vector<uint64_t> &friend_ids) override;
    /** 接受好友后增量写入旁路缓存。 */
    void AddFriendIdCache(uint64_t player_id, uint64_t friend_id) override;
    /** 删友后从旁路缓存摘除。 */
    void RemoveFriendIdCache(uint64_t player_id, uint64_t friend_id) override;
    /** 读旁路好友 id 列表；key 不存在返回 false（需回源 GameDB）。 */
    bool ListFriendIdsFromCache(uint64_t player_id, std::vector<uint64_t> *out) override;
    /** `friend:block:{id}`。未命中返回 false；已知空集返回 true 且 out 为空。 */
    bool ListBlockedIdsFromCache(uint64_t player_id, std::vector<uint64_t> *out) override;
    /** 全量替换拉黑旁路缓存（含空集，避免误判未命中）。 */
    bool ReplaceBlockCache(uint64_t player_id, const std::vector<uint64_t> &blocked_ids) override;
    /** 拉黑变更后删缓存，下次读强制回源。 */
    void InvalidateBlockCache(uint64_t player_id) override;
    /** 离线后好友列表用的最近在线时间，保留 30 天。 */
    void RememberLastSeen(uint64_t player_id, int64_t unix_sec) override;
    bool BatchLastSeen(const std::vector<uint64_t> &player_ids, std::vector<int64_t> *out) override;

    /** 上线/下线时回调（FriendService 注册 presence 扇出）。 */
    void SetFriendPresenceFn(FriendPresenceFn fn) override;

private:
    SessionStore() = default;
    std::string SessionKey(uint64_t player_id) const;
    std::string OpKey(const std::string &operation_id) const;
    std::string ReconnectPendingKey(const std::string &operation_id) const;
    bool LoadSession(uint64_t player_id, SessionRecord *out);
    bool ExpireIfGraceElapsed(uint64_t player_id, SessionRecord *rec);
    static std::string StateToString(SessionState s);
    static SessionState StateFromString(const std::string &s);
    std::string OnlineSetKey() const;
    std::string GraceIndexKey() const;
    std::string TransferDeadlineKey() const;
    void IndexGraceDeadline(uint64_t player_id, int64_t deadline_unix);
    void ClearGraceIndex(uint64_t player_id);
    void TrackOnline(uint64_t player_id);
    void UntrackOnline(uint64_t player_id);
    bool ConsumeKeyedQuota(const std::string &key, int limit, int window_sec);

    enum class OpBegin { Execute, Done, Pending, Error };
    OpBegin BeginOperation(const std::string &operation_id, AcquireSessionResult *cached,
                           std::string *op_kind_out, std::string *err);
    bool CompleteOperation(const std::string &operation_id, const std::string &op_kind,
                           const AcquireSessionResult &result);
    bool AbortOperation(const std::string &operation_id);
    bool LoadOperationResult(const std::string &operation_id, SessionOpStatus *status,
                             std::string *op_kind, AcquireSessionResult *out);
    bool AcquireSessionUnlocked(const AcquireSessionInput &in, AcquireSessionResult *out);

    bool available_ = false;
    int default_ttl_sec_ = 7200;
    int long_ttl_sec_ = 86400;
    int grace_sec_ = 45;  // MarkDisconnected 后允许重连的秒数
    int pool_size_ = 8;
    std::string key_prefix_ = "lunaserver:dev:";
    std::vector<std::string> logic_instance_ids_{"gl-0"};
    /** 保护 logic_instance_ids_ 等进程内配置；Redis 权威状态靠 Lua */
    mutable std::mutex cfg_mu_;
    std::function<void()> grace_after_load_hook_;
    FriendPresenceFn friend_presence_fn_ = nullptr;
};
