/**
 * @file SessionStoreSweep.cpp
 * @brief SessionStore 定时清扫与一致性对账任务（通常由 session 进程周期定时器驱动）。
 *
 * 包含五类后台巡检：
 * 1. ExpireDueDisconnected：清理断线宽限已到期的 DISCONNECTED 会话；
 * 2. ExpireDueTransfers：中止超时未提交的跨 Logic 迁移事务；
 * 3. ReclaimOrphanMapReservations：回收已下线玩家遗留的地图预占位；
 * 4. ReconcileGhostMapOccupancy：对账并清理非 ONLINE 玩家的幽灵分线占用；
 * 5. ExpireOnlineMissingGatewayClaim：Gateway 宕机/冷杀后清理失去 gw_claim 租约的孤儿 ONLINE 会话。
 */

#include "SessionSweepLuaEmbed.h"
#include "SessionStoreSweep.h"

#include "SessionStore.h"

#include "Logging.h"
#include "PlacementStore.h"
#include "RedisPool.h"
#include "ServerStats.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

/** 返回当前 Unix 秒级时间戳。 */
int64_t NowUnixSec() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

/** 将十进制字符串宽松解析为 uint64_t。 */
uint64_t ParseU64(const std::string &s) {
    return static_cast<uint64_t>(std::strtoull(s.c_str(), nullptr, 10));
}

}  // namespace

/**
 * @brief 批量清扫已过断线宽限期的玩家会话（单批上限 100 条）。
 *
 * 从 session:grace ZSET 取出 score <= now 的玩家，逐个执行 CAS 过期删除（ExpireIfGraceElapsed）；
 * 若期间玩家已重连恢复 ONLINE，仅清理残留宽限索引而不影响在线会话。
 */
size_t SessionStore::ExpireDueDisconnected(size_t limit) {
    if (!available_)
        return 0;
    size_t n = limit > 0 ? limit : 100;
    if (n > 100)
        n = 100;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return 0;
    std::vector<std::string> ids;
    if (!lease->Eval(
            "return redis.call('ZRANGEBYSCORE', KEYS[1], '-inf', ARGV[1], 'LIMIT', 0, ARGV[2])",
            {GraceIndexKey()}, {std::to_string(NowUnixSec()), std::to_string(n)}, &ids))
        return 0;
    // 提前归还连接，避免后续 LoadSession / ReleaseByPlayer / ExpireIfGraceElapsed 嵌套借池。
    lease = RedisPool::Lease();
    size_t expired = 0;
    for (const auto &s : ids) {
        const uint64_t pid = ParseU64(s);
        if (pid == 0)
            continue;
        SessionRecord rec;
        if (!LoadSession(pid, &rec)) {
            // 会话键已自然过期：补做地图占位释放、宽限索引清理与好友离线通知。
            PlacementStore::Instance().ReleaseByPlayer(pid);
            ClearGraceIndex(pid);
            if (friend_presence_fn_)
                friend_presence_fn_(pid, false);
            ++expired;
            continue;
        }
        if (ExpireIfGraceElapsed(pid, &rec)) {
            if (friend_presence_fn_)
                friend_presence_fn_(pid, false);
            ++expired;
            continue;
        }
        // 已重连回到 ONLINE，清理脏的宽限索引条目。
        if (rec.state == SessionState::Online)
            ClearGraceIndex(pid);
    }
    return expired;
}

/**
 * @brief 批量中止超时的跨 Logic 迁移记录（单批上限 100 条）。
 *
 * 由 kSweepExpireTransferLua 原子扫描 transfer:deadlines ZSET 并把超时会话恢复回原 ONLINE 路由，
 * 避免玩家因迁移中途异常永久卡在 TRANSFERRING 态。
 */
size_t SessionStore::ExpireDueTransfers(size_t limit) {
    if (!available_)
        return 0;
    size_t n = limit > 0 ? limit : 100;
    if (n > 100)
        n = 100;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return 0;
    const char *lua = kSweepExpireTransferLua;
    std::vector<std::string> reply;
    if (!lease->Eval(lua, {TransferDeadlineKey()},
                     {key_prefix_, std::to_string(NowUnixSec()), std::to_string(n)}, &reply) ||
        reply.empty()) {
        ServerStats::redis_lua_errors.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const size_t aborted = static_cast<size_t>(ParseU64(reply[0]));
    if (aborted > 0) {
        ServerStats::player_transfer_abort.fetch_add(aborted, std::memory_order_relaxed);
        LOG_WARN << "SessionStore: transfer timeout abort n=" << aborted;
    }
    return aborted;
}

/**
 * @brief 回收孤儿地图预占位（Reservation）：回调判定玩家会话是否仍合法持有占位。
 *
 * 保留条件：会话处于 DISCONNECTED（宽限期保留占位）或 ONLINE 且在 online:players 集合中；
 * 其余情况视为孤儿预占位，由 PlacementStore 回收名额。
 */
size_t SessionStore::ReclaimOrphanMapReservations(size_t limit) {
    if (!available_ || !PlacementStore::Instance().Available())
        return 0;
    return PlacementStore::Instance().ReclaimStaleReservations(
        [this](uint64_t player_id) {
            SessionRecord rec;
            if (!LoadSession(player_id, &rec))
                return false;
            if (rec.state == SessionState::Disconnected)
                return true;
            if (rec.state != SessionState::Online)
                return false;
            auto lease = RedisPool::Instance().Acquire();
            if (!lease)
                return false;
            std::vector<std::string> reply;
            if (!lease->Eval("return redis.call('SISMEMBER', KEYS[1], ARGV[1])", {OnlineSetKey()},
                             {std::to_string(player_id)}, &reply) ||
                reply.empty())
                return false;
            return reply[0] == "1";
        },
        limit);
}

/**
 * @brief 对账幽灵地图占用（Occupancy）：仅会话仍为 ONLINE 的玩家可保留分线人数计数。
 *
 * 用于修复异常断线或强杀导致的 map:occ 虚高（防止虚高人数提前触发分线 softcap）。
 */
size_t SessionStore::ReconcileGhostMapOccupancy(size_t limit) {
    if (!available_ || !PlacementStore::Instance().Available())
        return 0;
    return PlacementStore::Instance().ReconcileGhostOccupancy(
        [this](uint64_t player_id) {
            SessionRecord rec;
            if (!LoadSession(player_id, &rec))
                return false;
            return rec.state == SessionState::Online;
        },
        limit);
}

/**
 * @brief 清理所属 Gateway 租约（gw_claim:{gw}）已消失的孤儿 ONLINE 会话（按游标分页，单次最多 64 条）。
 *
 * Gateway 进程崩溃且租约过期后，其上绑定的连接必然已断，不能继续保留 ONLINE；
 * kSweepMissingClaimLua 会原子扫描一页并删除无主会话，随后本函数释放其地图占位并通知好友离线。
 */
size_t SessionStore::ExpireOnlineMissingGatewayClaim(size_t limit) {
    if (!available_)
        return 0;
    size_t n = limit > 0 ? limit : 64;
    if (n > 64)
        n = 64;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return 0;
    // 一次只抽一页。旧实现 SMEMBERS 后对每个在线玩家各打一次 Redis，
    // claim 还活着时 expired 一直是 0，600 人会把这一轮扫完，Session 事件循环卡住 1s 以上。
    static std::string cursor = "0";
    static const char *kLua = kSweepMissingClaimLua;
    std::vector<std::string> reply;
    if (!lease->Eval(kLua, {OnlineSetKey()}, {key_prefix_, std::to_string(n), cursor}, &reply) ||
        reply.empty())
        return 0;
    cursor = reply[0];
    // 归还连接后再逐个释放地图占位，防止嵌套借池。
    lease = RedisPool::Lease();
    size_t expired = 0;
    for (size_t i = 1; i < reply.size(); ++i) {
        const uint64_t pid = ParseU64(reply[i]);
        if (pid == 0)
            continue;
        PlacementStore::Instance().ReleaseByPlayer(pid);
        if (friend_presence_fn_)
            friend_presence_fn_(pid, false);
        ++expired;
        LOG_INFO << "SessionStore: ONLINE orphan expired (no gw_claim) player_id=" << pid;
    }
    if (expired > 0)
        ServerStats::session_grace_expire.fetch_add(expired, std::memory_order_relaxed);
    return expired;
}

