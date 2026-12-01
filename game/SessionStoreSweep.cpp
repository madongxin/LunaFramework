/**
 * @file SessionStoreSweep.cpp
 * @brief 宽限到期、转移超时、孤儿占位、幽灵占用、缺网关认领。
 * 从 SessionStore.cpp 原样搬迁，不改函数体。
 */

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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return 0;
    const char *lua = R"LUA(
local zkey = KEYS[1]
local prefix = ARGV[1]
local now = tonumber(ARGV[2]) or 0
local lim = tonumber(ARGV[3]) or 100
local ids = redis.call('ZRANGEBYSCORE', zkey, '-inf', now, 'LIMIT', 0, lim)
local n = 0
for _, pid in ipairs(ids) do
  local key = prefix .. 'session:' .. pid
  local st = redis.call('HGET', key, 'routeState') or ''
  local dl = tonumber(redis.call('HGET', key, 'transferDeadline') or '0') or 0
  if st == 'TRANSFERRING' and dl > 0 and now >= dl then
    redis.call('HSET', key, 'routeState', 'ONLINE')
    redis.call('HDEL', key, 'transferId', 'transferToLogic', 'transferMapId', 'transferEpoch',
      'transferDeadline')
    n = n + 1
  end
  redis.call('ZREM', zkey, pid)
end
return {tostring(n)}
)LUA";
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
    static const char kLua[] = R"LUA(
local setkey = KEYS[1]
local prefix = ARGV[1]
local lim = tonumber(ARGV[2]) or 64
local cursor = ARGV[3] or '0'
local page = redis.call('SSCAN', setkey, cursor, 'COUNT', lim)
local nextc = page[1]
local members = page[2]
local expired = {}
local claims = {}
local inspected = 0
for _, pid in ipairs(members) do
  inspected = inspected + 1
  if inspected > lim then break end
  local skey = prefix .. 'session:' .. pid
  local st = redis.call('HGET', skey, 'state')
  if not st then
    redis.call('SREM', setkey, pid)
    redis.call('ZREM', prefix .. 'session:grace', pid)
    expired[#expired + 1] = pid
  elseif st ~= 'ONLINE' then
    redis.call('SREM', setkey, pid)
  else
    local gw = redis.call('HGET', skey, 'gatewayId') or ''
    if gw ~= '' then
      local alive = claims[gw]
      if alive == nil then
        alive = redis.call('EXISTS', prefix .. 'gw_claim:' .. gw)
        claims[gw] = alive
      end
      if alive == 0 then
        redis.call('DEL', skey)
        redis.call('SREM', setkey, pid)
        redis.call('ZREM', prefix .. 'session:grace', pid)
        expired[#expired + 1] = pid
      end
    end
  end
end
local out = {tostring(nextc)}
for _, pid in ipairs(expired) do out[#out + 1] = pid end
return out
)LUA";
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

