#pragma once

/**
 * @file IGameDbRepository.h
 * @brief GameDB 异步仓储接口：账号/角色等持久化抽象
 *
 * Auth/Logic 经 brpc 或本接口访问；Formal 下非 gamedb 进程禁止直连 MySQL。
 * 从 runtime/ 挪到 interfaces/，类仍在全局命名空间，调用点不用改。
 */

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

struct GameDbGrantedItem {
    uint64_t asset_id = 0;
    uint32_t count = 0;
};

struct GameDbMailClaimRequest {
    uint64_t player_id = 0;
    uint64_t mail_id = 0;
    std::string idempotency_key;
    std::string trace_id;
    int64_t inventory_soft_cap = 999999;
    /** 提交时的内存背包快照，供 worker 内软上限校验（不在 DB 线程读 GameLogic） */
    std::unordered_map<uint32_t, uint32_t> bag_snapshot;
};

struct GameDbMailClaimResult {
    bool ok = false;
    bool idempotent_hit = false;
    /** 仅首次事务成功入账时为 true；幂等命中为 false，避免重复改内存 */
    bool should_apply_memory = false;
    std::string error_code;
    std::string message;
    std::string attachment_state;
    int64_t mail_row_version = 0;
    std::vector<GameDbGrantedItem> grants;
    /** 内存对齐用的版本。首次入账是提交后的版本；幂等命中是该邮件原始入账版本，不是玩家当前版本。 */
    uint64_t asset_version = 0;
    std::string claim_tx_id;
    uint64_t asset_version_at_claim = 0;
    bool receipt_verifiable = false;
};

class IGameDbRepository {
public:
    virtual ~IGameDbRepository() = default;

    virtual void Start(int worker_count = 2) = 0;
    virtual void Stop() = 0;
    virtual bool started() const = 0;

    using MailClaimDone = std::function<void(GameDbMailClaimResult)>;

    /** 异步领取：完成回调在 GameDB worker 线程触发 */
    virtual void ClaimMailAttachmentsAsync(GameDbMailClaimRequest req, MailClaimDone done) = 0;

    /** 同步领取（MailBrpc/单测；禁止在 Reactor IO / 玩家串行线程调用） */
    virtual GameDbMailClaimResult ClaimMailAttachments(GameDbMailClaimRequest req) = 0;
};

namespace luna {
namespace db {
using ::IGameDbRepository;
}  // namespace db
}  // namespace luna
