/**
 * @file SessionStoreSweep.cpp
 * @brief 宽限到期、转移超时、孤儿占位、幽灵占用、缺网关认领。
 * 从 SessionStore.cpp 原样搬迁，不改函数体。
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

int64_t NowUnixSec() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

uint64_t ParseU64(const std::string &s) {
    return static_cast<uint64_t>(std::strtoull(s.c_str(), nullptr, 10));
}

}  // namespace

size_t SessionStore::ExpireDueDisconnected(size_t limit) {
    if (!available_)
        return 0;
    size_t n = limit > 0 ? limit : 100;
    if (n > 100)
        n = 100;
    IRedisPool &redis_pool_4 = RedisPool::Instance();
    auto lease = redis_pool_4.Acquire();
    if (!lease)
        return 0;
    std::vector<std::string> ids;
    if (!lease->Eval(
            "return redis.call('ZRANGEBYSCORE', KEYS[1], '-inf', ARGV[1], 'LIMIT', 0, ARGV[2])",
            {GraceIndexKey()}, {std::to_string(NowUnixSec()), std::to_string(n)}, &ids))
        return 0;
    lease = RedisPool::Lease();
    size_t expired = 0;
    for (const auto &s : ids) {
        const uint64_t pid = ParseU64(s);
        if (pid == 0)
            continue;
        SessionRecord rec;
        if (!LoadSession(pid, &rec)) {
            IPlacementStore &placement_6 = PlacementStore::Instance();
            placement_6.ReleaseByPlayer(pid);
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
        if (rec.state == SessionState::Online)
            ClearGraceIndex(pid);
    }
    return expired;
}

size_t SessionStore::ExpireDueTransfers(size_t limit) {
    if (!available_)
        return 0;
    size_t n = limit > 0 ? limit : 100;
    if (n > 100)
        n = 100;
    IRedisPool &redis_pool_3 = RedisPool::Instance();
    auto lease = redis_pool_3.Acquire();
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

size_t SessionStore::ReclaimOrphanMapReservations(size_t limit) {
    IPlacementStore &placement_5 = PlacementStore::Instance();
    if (!available_ || !placement_5.Available())
        return 0;
    IPlacementStore &placement_4 = PlacementStore::Instance();
    return placement_4.ReclaimStaleReservations(
        [this](uint64_t player_id) {
            SessionRecord rec;
            if (!LoadSession(player_id, &rec))
                return false;
            if (rec.state == SessionState::Disconnected)
                return true;
            if (rec.state != SessionState::Online)
                return false;
            IRedisPool &redis_pool_2 = RedisPool::Instance();
            auto lease = redis_pool_2.Acquire();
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

size_t SessionStore::ReconcileGhostMapOccupancy(size_t limit) {
    IPlacementStore &placement_3 = PlacementStore::Instance();
    if (!available_ || !placement_3.Available())
        return 0;
    IPlacementStore &placement_2 = PlacementStore::Instance();
    return placement_2.ReconcileGhostOccupancy(
        [this](uint64_t player_id) {
            SessionRecord rec;
            if (!LoadSession(player_id, &rec))
                return false;
            return rec.state == SessionState::Online;
        },
        limit);
}

size_t SessionStore::ExpireOnlineMissingGatewayClaim(size_t limit) {
    if (!available_)
        return 0;
    size_t n = limit > 0 ? limit : 64;
    if (n > 64)
        n = 64;
    IRedisPool &redis_pool_1 = RedisPool::Instance();
    auto lease = redis_pool_1.Acquire();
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
    lease = RedisPool::Lease();
    size_t expired = 0;
    for (size_t i = 1; i < reply.size(); ++i) {
        const uint64_t pid = ParseU64(reply[i]);
        if (pid == 0)
            continue;
        IPlacementStore &placement_1 = PlacementStore::Instance();
        placement_1.ReleaseByPlayer(pid);
        if (friend_presence_fn_)
            friend_presence_fn_(pid, false);
        ++expired;
        LOG_INFO << "SessionStore: ONLINE orphan expired (no gw_claim) player_id=" << pid;
    }
    if (expired > 0)
        ServerStats::session_grace_expire.fetch_add(expired, std::memory_order_relaxed);
    return expired;
}

