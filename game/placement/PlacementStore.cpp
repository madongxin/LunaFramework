/**
 * @file PlacementStore.cpp
 * @brief 地图占位 Redis Lua/CAS 实现（LINE/DUNGEON/对账）
 */

#include "PlacementStore.h"
#include "LockWaitProbe.h"

#include "HealthyLogicSnapshot.h"
#include "Logging.h"
#include "RedisPool.h"
#include "PlacementStoreLua.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <sstream>
#include <vector>

namespace {

int64_t NowUnixSec() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

uint64_t ParseU64(const std::string &s) {
    return static_cast<uint64_t>(std::strtoull(s.c_str(), nullptr, 10));
}

uint32_t EffectiveRealmId(uint32_t realm_id) { return realm_id == 0 ? 1u : realm_id; }

int64_t ParseI64(const std::string &s) {
    return static_cast<int64_t>(std::strtoll(s.c_str(), nullptr, 10));
}

bool FillFromReply(const std::vector<std::string> &r, PlacementRecord *out) {
    // ok, msg, id, realm, tpl, owner, epoch, route_ver, state, updated, lease
    if (!out || r.size() < 11 || r[0] != "1")
        return false;
    out->map_instance_id = ParseU64(r[2]);
    out->realm_id = static_cast<uint32_t>(ParseU64(r[3]));
    out->map_template_id = ParseU64(r[4]);
    out->owner_logic_server_id = r[5];
    out->owner_epoch = ParseU64(r[6]);
    out->route_version = ParseU64(r[7]);
    out->state = PlacementStore::StateFromString(r[8]);
    out->updated_at = ParseI64(r[9]);
    out->lease_until = ParseI64(r[10]);
    if (r.size() > 13)
        out->kind = r[13];
    if (r.size() > 14)
        out->line_no = static_cast<uint32_t>(ParseU64(r[14]));
    if (r.size() > 15)
        out->soft_cap = static_cast<uint32_t>(ParseU64(r[15]));
    if (r.size() > 16)
        out->hard_cap = static_cast<uint32_t>(ParseU64(r[16]));
    return true;
}

using namespace placement_store_lua;

}  // namespace

PlacementStore &PlacementStore::Instance() {
    static PlacementStore g;
    return g;
}

std::string PlacementStore::StateToString(PlacementState s) {
    switch (s) {
    case PlacementState::Creating:
        return "CREATING";
    case PlacementState::Ready:
        return "READY";
    case PlacementState::Frozen:
        return "FROZEN";
    case PlacementState::Migrating:
        return "MIGRATING";
    case PlacementState::Recovering:
        return "RECOVERING";
    case PlacementState::Draining:
        return "DRAINING";
    default:
        return "CLOSED";
    }
}

PlacementState PlacementStore::StateFromString(const std::string &s) {
    if (s == "CREATING")
        return PlacementState::Creating;
    if (s == "READY")
        return PlacementState::Ready;
    if (s == "FROZEN")
        return PlacementState::Frozen;
    if (s == "MIGRATING")
        return PlacementState::Migrating;
    if (s == "RECOVERING")
        return PlacementState::Recovering;
    if (s == "DRAINING")
        return PlacementState::Draining;
    return PlacementState::Closed;
}

/** 对齐 Session key_prefix 与默认 lease；依赖已 Init 的 RedisPool。 */
bool PlacementStore::InitFromSessionPrefix(const std::string &key_prefix, int default_lease_sec) {
    if (!key_prefix.empty())
        key_prefix_ = key_prefix;
    if (default_lease_sec > 0)
        default_lease_sec_ = default_lease_sec;
    IRedisPool &redis_pool_30 = RedisPool::Instance();
    available_ = redis_pool_30.ready();
    if (available_)
        LOG_INFO << "PlacementStore ready prefix=" << key_prefix_
                 << " lease_sec=" << default_lease_sec_;
    return available_;
}

void PlacementStore::SetLineStatusHook(LineStatusHook hook) {
    luna::base::LockWaitProbe probe("placement_cfg_mu");
    std::lock_guard<std::mutex> lk(cfg_mu_);
    line_status_hook_ = hook;
}

bool PlacementStore::HasLineStatusHook() const {
    std::lock_guard<std::mutex> lk(cfg_mu_);
    return static_cast<bool>(line_status_hook_);
}

void PlacementStore::FireLineStatus(uint32_t realm_id, uint64_t map_template_id) {
    LineStatusHook hook = nullptr;
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        hook = line_status_hook_;
    }
    if (!hook || map_template_id == 0)
        return;
    hook(realm_id == 0 ? 1 : realm_id, map_template_id);
}

void PlacementStore::SetLogicOwners(std::vector<std::string> owners, bool publish_snapshot) {
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        if (owners_ != owners)
            owners_ = std::move(owners);
        // 不重置 rr_：每次 Discover 清零会把 PickOwner / PickHealthyOwner 钉在 owners[0]
    }
    if (publish_snapshot) {
        auto snap = std::make_shared<HealthyLogicSnapshot>();
        snap->source = HealthyLogicSnapshot::Source::kStatic;
        snap->instance_ids = [&] {
            std::lock_guard<std::mutex> lk(cfg_mu_);
            return owners_;
        }();
        snap->state = snap->instance_ids.empty() ? HealthyLogicSnapshot::State::kEmpty
                                                 : HealthyLogicSnapshot::State::kBootstrap;
        HealthyLogicSnapshotStore::Instance().Publish(snap);
    }
}

std::vector<std::string> PlacementStore::OwnersForPick() const {
    auto snap = HealthyLogicSnapshotStore::Instance().Current();
    if (snap && snap->version > 0)
        return snap->instance_ids;
    std::lock_guard<std::mutex> lk(cfg_mu_);
    return owners_;
}

std::string PlacementStore::InstKey(uint64_t id) const {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%smap:inst:%llu", key_prefix_.c_str(),
                  static_cast<unsigned long long>(id));
    return buf;
}

std::string PlacementStore::TplKey(uint32_t realm, uint64_t tpl) const {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%smap:tpl:%u:%llu", key_prefix_.c_str(), realm,
                  static_cast<unsigned long long>(tpl));
    return buf;
}

std::string PlacementStore::IdGenKey() const { return key_prefix_ + "map:idgen"; }

bool PlacementStore::HasHealthyOwners() const { return !OwnersForPick().empty(); }

std::string PlacementStore::CreateOwnerHint(const std::string &preferred) const {
    if (!HasHealthyOwners())
        return {};
    if (preferred.empty())
        return {};
    const auto owners = OwnersForPick();
    for (const auto &o : owners) {
        if (o == preferred)
            return preferred;
    }
    return {};
}

std::string PlacementStore::HealthyOwnersCsv() const {
    const auto owners = OwnersForPick();
    if (owners.empty())
        return {};
    std::ostringstream os;
    for (size_t i = 0; i < owners.size(); ++i) {
        if (i)
            os << ',';
        os << owners[i];
    }
    return os.str();
}

std::string PlacementStore::PoolKey(uint32_t realm, uint64_t tpl) const {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%smap:pool:%u:%llu", key_prefix_.c_str(), realm,
                  static_cast<unsigned long long>(tpl));
    return buf;
}

std::string PlacementStore::OccKey(uint64_t map_instance_id) const {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%smap:occ:%llu", key_prefix_.c_str(),
                  static_cast<unsigned long long>(map_instance_id));
    return buf;
}

std::string PlacementStore::PresKey(uint64_t player_id) const {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%smap:pres:%llu", key_prefix_.c_str(),
                  static_cast<unsigned long long>(player_id));
    return buf;
}

std::string PlacementStore::OpKey(uint64_t player_id, const std::string &operation_id) const {
    return key_prefix_ + "map:op:" + std::to_string(player_id) + ":" + operation_id;
}

std::string PlacementStore::MembersKey(uint64_t map_instance_id) const {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%smap:members:%llu", key_prefix_.c_str(),
                  static_cast<unsigned long long>(map_instance_id));
    return buf;
}

std::string PlacementStore::IdleKey() const { return key_prefix_ + "map:idle"; }

void PlacementStore::SetPublicMapCapacity(uint32_t n) {
    if (n > 0)
        public_capacity_ = n;
}

bool PlacementStore::ReservePublicSlot(const ResolveOrCreateInput &in, ResolveOrCreateResult *out) {
    if (!out)
        return false;
    *out = ResolveOrCreateResult{};
    if (!available_) {
        out->message = "placement store unavailable";
        out->error_code = "UNAVAILABLE";
        return false;
    }
    if (in.player_id == 0 || in.map_template_id == 0) {
        out->message = "player_id and map_template_id required";
        out->error_code = "INVALID_ARG";
        return false;
    }
    if (!HasHealthyOwners()) {
        out->message = "no healthy gamelogic";
        out->error_code = "NO_HEALTHY_GAMELOGIC";
        return false;
    }
    const std::string owner = CreateOwnerHint(in.preferred_owner);
    IRedisPool &redis_pool_29 = RedisPool::Instance();
    auto lease = redis_pool_29.Acquire();
    if (!lease) {
        out->message = "redis pool exhausted";
        out->error_code = "POOL_EXHAUSTED";
        return false;
    }
    const uint32_t cap = in.capacity > 0 ? in.capacity : public_capacity_;
    const std::string op =
        in.operation_id.empty()
            ? ("enter:" + std::to_string(in.player_id) + ":" + std::to_string(in.map_template_id))
            : in.operation_id;
    const uint32_t realm = EffectiveRealmId(in.realm_id);
    std::vector<std::string> keys{PoolKey(realm, in.map_template_id), IdGenKey(),
                                  PresKey(in.player_id), OpKey(in.player_id, op)};
    std::vector<std::string> args{
        key_prefix_,
        std::to_string(realm),
        std::to_string(in.map_template_id),
        std::to_string(in.player_id),
        op,
        std::to_string(cap),
        std::to_string(in.map_instance_id),
        owner,
        std::to_string(NowUnixSec()),
        std::to_string(default_lease_sec_),
        HealthyOwnersCsv(),
    };
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaReserveSlot, keys, args, &reply) || reply.size() < 3) {
        out->message = "reserve lua failed";
        out->error_code = "LUA_FAILED";
        return false;
    }
    if (reply[0] != "1") {
        out->message = reply.size() > 2 ? reply[2] : "rejected";
        out->error_code = reply.size() > 1 ? reply[1] : "REJECTED";
        return false;
    }
    if (!FillFromReply(reply, &out->placement)) {
        out->message = "bad placement reply";
        out->error_code = "BAD_REPLY";
        return false;
    }
    if (reply.size() > 11)
        out->occupancy = static_cast<uint32_t>(ParseU64(reply[11]));
    if (reply.size() > 12)
        out->idempotent_hit = (reply[12] == "1");
    out->ok = true;
    out->message = "ok";
    return true;
}

bool PlacementStore::ConfirmSlot(uint64_t player_id, uint64_t map_instance_id) {
    if (!available_ || player_id == 0)
        return false;
    IRedisPool &redis_pool_28 = RedisPool::Instance();
    auto lease = redis_pool_28.Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys{PresKey(player_id)};
    std::vector<std::string> args{std::to_string(map_instance_id), key_prefix_};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaConfirmSlot, keys, args, &reply) || reply.empty())
        return false;
    const bool ok = reply[0] == "1";
    if (ok && map_instance_id != 0 && HasLineStatusHook()) {
        PlacementRecord rec;
        if (Get(map_instance_id, &rec) && rec.map_template_id != 0)
            FireLineStatus(rec.realm_id, rec.map_template_id);
    }
    return ok;
}

bool PlacementStore::ReleaseByPlayer(uint64_t player_id) {
    if (!available_ || player_id == 0)
        return false;
    IRedisPool &redis_pool_27 = RedisPool::Instance();
    auto lease = redis_pool_27.Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys{PresKey(player_id)};
    std::vector<std::string> args{key_prefix_, std::to_string(player_id),
                                  std::to_string(NowUnixSec())};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaReleaseSlot, keys, args, &reply) || reply.empty())
        return false;
    const bool ok = reply[0] == "1";
    if (ok && reply.size() > 2 && HasLineStatusHook()) {
        const uint64_t inst = ParseU64(reply[2]);
        PlacementRecord rec;
        if (inst != 0 && Get(inst, &rec) && rec.map_template_id != 0)
            FireLineStatus(rec.realm_id, rec.map_template_id);
    }
    return ok;
}

/** 重连成功：把 parked pres 加回 occ。 */
bool PlacementStore::ResumeParked(uint64_t player_id) {
    if (!available_ || player_id == 0)
        return false;
    IRedisPool &redis_pool_26 = RedisPool::Instance();
    auto lease = redis_pool_26.Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys{PresKey(player_id)};
    std::vector<std::string> args{key_prefix_, std::to_string(player_id)};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaResumeParked, keys, args, &reply) || reply.empty())
        return false;
    const bool ok = reply[0] == "1";
    if (ok && reply.size() > 2 && HasLineStatusHook()) {
        const uint64_t inst = ParseU64(reply[2]);
        PlacementRecord rec;
        if (inst != 0 && Get(inst, &rec) && rec.map_template_id != 0)
            FireLineStatus(rec.realm_id, rec.map_template_id);
    }
    return ok;
}

size_t
PlacementStore::ReconcileGhostOccupancy(const std::function<bool(uint64_t player_id)> &keep_online,
                                        size_t limit) {
    if (!available_)
        return 0;
    const size_t cap = limit > 0 ? limit : 128;
    size_t n = 0;
    size_t inspected = 0;
    static std::string cursor_hold = "0";
    std::string cursor = cursor_hold;
    const std::string match = key_prefix_ + "map:occ:*";
    static const char kScanOcc[] = R"LUA(
local cursor = ARGV[1]
local match = ARGV[2]
local cnt = tonumber(ARGV[3]) or 16
local r = redis.call('SCAN', cursor, 'MATCH', match, 'COUNT', cnt)
local nextc = r[1]
local keys = r[2]
local out = {tostring(nextc)}
for _, k in ipairs(keys) do
  out[#out + 1] = k
end
return out
)LUA";
    static const char kSremPark[] = R"LUA(
local occ = KEYS[1]
local pres = KEYS[2]
local prefix = ARGV[1]
local player = ARGV[2]
local now = tonumber(ARGV[3]) or 0
local removed = redis.call('SREM', occ, player)
if removed == 0 then return {'0', 'MISS'} end
local inst = string.match(occ, 'map:occ:(%d+)$') or '0'
if redis.call('EXISTS', pres) == 1 then
  redis.call('HSET', pres, 'state', 'parked', 'parkedAt', tostring(now))
end
local left = tonumber(redis.call('SCARD', occ)) or 0
if left == 0 and inst ~= '0' then
  redis.call('HSET', prefix .. 'map:inst:' .. inst, 'lastOccupiedAt', tostring(now))
  redis.call('ZADD', prefix .. 'map:idle', now, inst)
end
return {'1', 'OK', inst}
)LUA";
    int rounds = 0;
    do {
        IRedisPool &redis_pool_25 = RedisPool::Instance();
        auto lease = redis_pool_25.Acquire();
        if (!lease)
            break;
        std::vector<std::string> reply;
        if (!lease->Eval(kScanOcc, {}, {cursor, match, "256"}, &reply) || reply.empty())
            break;
        cursor = reply[0];
        lease = RedisPool::Lease();
        for (size_t i = 1; i < reply.size() && inspected < cap && n < cap; ++i) {
            const std::string &occ_key = reply[i];
            IRedisPool &redis_pool_24 = RedisPool::Instance();
            auto lease2 = redis_pool_24.Acquire();
            if (!lease2)
                break;
            // 抽样，禁止 SMEMBERS 整条分线。在线玩家也计入 inspected，避免 600 人时扫完整集。
            std::vector<std::string> members;
            const size_t want = cap - inspected;
            if (!lease2->Eval(
                    "local m = redis.call('SRANDMEMBER', KEYS[1], tonumber(ARGV[1])) "
                    "if type(m) ~= 'table' then if m then return {m} else return {} end end return m",
                    {occ_key}, {std::to_string(want)}, &members)) {
                lease2 = RedisPool::Lease();
                continue;
            }
            lease2 = RedisPool::Lease();
            for (const auto &ms : members) {
                const uint64_t pid = ParseU64(ms);
                if (pid == 0)
                    continue;
                ++inspected;
                if (keep_online && keep_online(pid)) {
                    if (inspected >= cap)
                        break;
                    continue;
                }
                IRedisPool &redis_pool_23 = RedisPool::Instance();
                auto lease3 = redis_pool_23.Acquire();
                if (!lease3)
                    break;
                std::vector<std::string> r2;
                if (lease3->Eval(kSremPark, {occ_key, PresKey(pid)},
                                 {key_prefix_, ms, std::to_string(NowUnixSec())}, &r2) &&
                    !r2.empty() && r2[0] == "1") {
                    ++n;
                    if (r2.size() > 2 && HasLineStatusHook()) {
                        const uint64_t inst = ParseU64(r2[2]);
                        PlacementRecord rec;
                        if (inst != 0 && Get(inst, &rec) && rec.map_template_id != 0)
                            FireLineStatus(rec.realm_id, rec.map_template_id);
                    }
                }
                lease3 = RedisPool::Lease();
                if (n >= cap || inspected >= cap)
                    break;
            }
        }
        if (inspected >= cap || n >= cap)
            break;
        if (++rounds > 8)
            break;
    } while (cursor != "0" && inspected < cap && n < cap);
    cursor_hold = cursor;
    return n;
}

size_t PlacementStore::ReclaimStaleReservations(
    const std::function<bool(uint64_t player_id)> &keep_reservation, size_t limit) {
    if (!available_)
        return 0;
    const size_t cap = limit > 0 ? limit : 64;
    size_t n = 0;
    size_t inspected = 0;
    // 页内没看完的 pid 留到下一次，避免 SCAN 游标已经跳过它们。
    static std::string cursor_hold = "0";
    static std::vector<std::string> pending;
    const std::string match = key_prefix_ + "map:pres:*";
    static const char kScanPres[] = R"LUA(
local cursor = ARGV[1]
local match = ARGV[2]
local cnt = tonumber(ARGV[3]) or 32
local r = redis.call('SCAN', cursor, 'MATCH', match, 'COUNT', cnt)
local nextc = r[1]
local keys = r[2]
local out = {tostring(nextc)}
for _, k in ipairs(keys) do
  local pid = string.match(k, '(%d+)$')
  if pid then out[#out + 1] = pid end
end
return out
)LUA";
    if (pending.empty()) {
        IRedisPool &redis_pool_22 = RedisPool::Instance();
        auto lease = redis_pool_22.Acquire();
        if (!lease)
            return 0;
        std::vector<std::string> reply;
        // COUNT 是字典抽样，不是命中数。库里有几万个键时，小 COUNT 几乎扫不到目标。
        if (!lease->Eval(kScanPres, {}, {cursor_hold, match, "256"}, &reply) || reply.empty())
            return 0;
        cursor_hold = reply[0];
        pending.assign(reply.begin() + 1, reply.end());
    }
    while (!pending.empty() && inspected < cap && n < cap) {
        const uint64_t pid = ParseU64(pending.back());
        pending.pop_back();
        if (pid == 0)
            continue;
        ++inspected;
        if (keep_reservation && keep_reservation(pid))
            continue;
        if (ReleaseByPlayer(pid))
            ++n;
    }
    return n;
}

std::string PlacementStore::QueueKey(uint32_t realm, uint64_t tpl, uint32_t line_no) const {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%smap:queue:%u:%llu:%u", key_prefix_.c_str(), realm,
                  static_cast<unsigned long long>(tpl), line_no);
    return buf;
}

bool PlacementStore::SwitchLine(const SwitchLineInput &in, ResolveOrCreateResult *out) {
    if (!out)
        return false;
    *out = ResolveOrCreateResult{};
    if (!available_) {
        out->message = "placement store unavailable";
        out->error_code = "UNAVAILABLE";
        return false;
    }
    if (in.player_id == 0 || in.map_template_id == 0 || in.line_no == 0) {
        out->message = "player_id, map_template_id and line_no required";
        out->error_code = "ERR_INVALID_ARGUMENT";
        return false;
    }
    IRedisPool &redis_pool_21 = RedisPool::Instance();
    auto lease = redis_pool_21.Acquire();
    if (!lease) {
        out->message = "redis pool exhausted";
        out->error_code = "POOL_EXHAUSTED";
        return false;
    }
    const uint32_t realm = EffectiveRealmId(in.realm_id);
    const uint32_t soft = in.soft_cap > 0 ? in.soft_cap : 200;
    const uint32_t hard = in.hard_cap > 0 ? in.hard_cap : 400;
    const std::string op = in.operation_id.empty() ? ("switch:" + std::to_string(in.player_id) +
                                                      ":" + std::to_string(in.map_template_id) +
                                                      ":L" + std::to_string(in.line_no))
                                                   : in.operation_id;
    std::vector<std::string> keys{PresKey(in.player_id), OpKey(in.player_id, op)};
    std::vector<std::string> args{
        key_prefix_,
        std::to_string(realm),
        std::to_string(in.map_template_id),
        std::to_string(in.player_id),
        op,
        std::to_string(in.line_no),
        std::to_string(soft),
        std::to_string(hard),
        std::to_string(NowUnixSec()),
        std::to_string(default_lease_sec_),
        HealthyOwnersCsv(),
    };
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaSwitchLine, keys, args, &reply) || reply.size() < 3) {
        out->message = "switch line lua failed";
        out->error_code = "LUA_FAILED";
        return false;
    }
    if (reply[0] != "1") {
        out->message = reply.size() > 2 ? reply[2] : "rejected";
        out->error_code = reply.size() > 1 ? reply[1] : "REJECTED";
        return false;
    }
    if (!FillFromReply(reply, &out->placement)) {
        out->message = "bad placement reply";
        out->error_code = "BAD_REPLY";
        return false;
    }
    if (reply.size() > 11)
        out->occupancy = static_cast<uint32_t>(ParseU64(reply[11]));
    if (reply.size() > 12)
        out->idempotent_hit = (reply[12] == "1");
    if (out->placement.kind.empty())
        out->placement.kind = "LINE";
    out->ok = true;
    out->message = "ok";
    FireLineStatus(out->placement.realm_id, out->placement.map_template_id);
    return true;
}

bool PlacementStore::EnqueueMap(const EnqueueMapInput &in, EnqueueMapResult *out) {
    if (!out)
        return false;
    *out = EnqueueMapResult{};
    if (!available_) {
        out->message = "placement store unavailable";
        out->error_code = "UNAVAILABLE";
        return false;
    }
    if (in.player_id == 0 || in.map_template_id == 0 || in.line_no == 0) {
        out->message = "player_id, map_template_id and line_no required";
        out->error_code = "ERR_INVALID_ARGUMENT";
        return false;
    }
    IRedisPool &redis_pool_20 = RedisPool::Instance();
    auto lease = redis_pool_20.Acquire();
    if (!lease) {
        out->message = "redis pool exhausted";
        out->error_code = "POOL_EXHAUSTED";
        return false;
    }
    const uint32_t realm = EffectiveRealmId(in.realm_id);
    const uint32_t hard = in.hard_cap > 0 ? in.hard_cap : 400;
    std::vector<std::string> keys;
    std::vector<std::string> args{
        key_prefix_,
        std::to_string(realm),
        std::to_string(in.map_template_id),
        std::to_string(in.player_id),
        std::to_string(in.line_no),
        in.queue_token,
        std::to_string(NowUnixSec()),
        std::to_string(hard),
    };
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaEnqueueMap, keys, args, &reply) || reply.size() < 3) {
        out->message = "enqueue lua failed";
        out->error_code = "LUA_FAILED";
        return false;
    }
    if (reply[0] != "1") {
        out->message = reply.size() > 2 ? reply[2] : "rejected";
        out->error_code = reply.size() > 1 ? reply[1] : "REJECTED";
        return false;
    }
    out->ok = true;
    out->message = "ok";
    if (reply.size() > 2)
        out->queue_token = reply[2];
    if (reply.size() > 3)
        out->queue_position = static_cast<uint32_t>(ParseU64(reply[3]));
    if (reply.size() > 4)
        out->queue_length = static_cast<uint32_t>(ParseU64(reply[4]));
    if (reply.size() > 5)
        out->line_no = static_cast<uint32_t>(ParseU64(reply[5]));
    if (reply.size() > 6)
        out->ready = (reply[6] == "1");
    return true;
}

bool PlacementStore::Drain(uint64_t map_instance_id, const std::string &reason,
                           PlacementRecord *out, std::string *err) {
    (void)reason;
    if (!available_ || map_instance_id == 0) {
        if (err)
            *err = "invalid arg";
        return false;
    }
    IRedisPool &redis_pool_19 = RedisPool::Instance();
    auto lease = redis_pool_19.Acquire();
    if (!lease) {
        if (err)
            *err = "pool exhausted";
        return false;
    }
    std::vector<std::string> keys{InstKey(map_instance_id)};
    std::vector<std::string> args{std::to_string(NowUnixSec())};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaDrainMap, keys, args, &reply) || reply.size() < 3) {
        if (err)
            *err = "lua failed";
        return false;
    }
    if (reply[0] != "1") {
        if (err)
            *err = reply.size() > 2 ? reply[2] : reply[1];
        return false;
    }
    PlacementRecord rec;
    if (!FillFromReply(reply, &rec)) {
        if (err)
            *err = "bad reply";
        return false;
    }
    rec.map_instance_id = map_instance_id;
    if (out)
        *out = rec;
    return true;
}

bool PlacementStore::ListOccupants(uint64_t map_instance_id, std::vector<uint64_t> *out) {
    if (!out)
        return false;
    out->clear();
    if (!available_ || map_instance_id == 0)
        return false;
    IRedisPool &redis_pool_18 = RedisPool::Instance();
    auto lease = redis_pool_18.Acquire();
    if (!lease)
        return false;
    std::vector<std::string> members;
    if (!lease->SMembers(OccKey(map_instance_id), &members))
        return false;
    for (const auto &m : members) {
        const uint64_t pid = ParseU64(m);
        if (pid != 0)
            out->push_back(pid);
    }
    return true;
}

bool PlacementStore::GetPlayerPresence(uint64_t player_id, uint64_t *map_instance_id) {
    if (!map_instance_id)
        return false;
    *map_instance_id = 0;
    if (!available_ || player_id == 0)
        return false;
    IRedisPool &redis_pool_17 = RedisPool::Instance();
    auto lease = redis_pool_17.Acquire();
    if (!lease)
        return false;
    std::map<std::string, std::string> fields;
    if (!lease->HGetAll(PresKey(player_id), &fields))
        return false;
    auto it = fields.find("mapInstanceId");
    if (it != fields.end())
        *map_instance_id = ParseU64(it->second);
    return true;
}

uint32_t PlacementStore::Occupancy(uint64_t map_instance_id) {
    if (!available_ || map_instance_id == 0)
        return 0;
    IRedisPool &redis_pool_16 = RedisPool::Instance();
    auto lease = redis_pool_16.Acquire();
    if (!lease)
        return 0;
    std::vector<std::string> keys{OccKey(map_instance_id)};
    std::vector<std::string> args;
    std::vector<std::string> reply;
    if (!lease->Eval("return redis.call('SCARD', KEYS[1])", keys, args, &reply) || reply.empty())
        return 0;
    return static_cast<uint32_t>(ParseU64(reply[0]));
}

int64_t PlacementStore::SumAllOccupancy(size_t max_keys) {
    if (!available_)
        return 0;
    const size_t lim = max_keys > 0 ? max_keys : 64;
    static const char kLua[] = R"LUA(
local cursor = '0'
local match = ARGV[1]
local lim = tonumber(ARGV[2]) or 64
local total = 0
local nkeys = 0
repeat
  local r = redis.call('SCAN', cursor, 'MATCH', match, 'COUNT', 16)
  cursor = r[1]
  for _, k in ipairs(r[2]) do
    total = total + (tonumber(redis.call('SCARD', k)) or 0)
    nkeys = nkeys + 1
    if nkeys >= lim then return {tostring(total)} end
  end
until cursor == '0'
return {tostring(total)}
)LUA";
    IRedisPool &redis_pool_15 = RedisPool::Instance();
    auto lease = redis_pool_15.Acquire();
    if (!lease)
        return 0;
    std::vector<std::string> reply;
    if (!lease->Eval(kLua, {}, {key_prefix_ + "map:occ:*", std::to_string(lim)}, &reply) ||
        reply.empty())
        return 0;
    return ParseI64(reply[0]);
}

std::string PlacementStore::LinesKey(uint32_t realm, uint64_t tpl) const {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%smap:lines:%u:%llu", key_prefix_.c_str(), realm,
                  static_cast<unsigned long long>(tpl));
    return buf;
}

std::string PlacementStore::LineKey(uint32_t realm, uint64_t tpl, uint32_t line_no) const {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%smap:line:%u:%llu:%u", key_prefix_.c_str(), realm,
                  static_cast<unsigned long long>(tpl), line_no);
    return buf;
}

bool PlacementStore::ReserveLine(const ResolveOrCreateInput &in, ResolveOrCreateResult *out) {
    if (!out)
        return false;
    *out = ResolveOrCreateResult{};
    if (!available_) {
        out->message = "placement store unavailable";
        out->error_code = "UNAVAILABLE";
        return false;
    }
    if (in.player_id == 0 || in.map_template_id == 0) {
        out->message = "player_id and map_template_id required";
        out->error_code = "INVALID_ARG";
        return false;
    }
    if (!HasHealthyOwners()) {
        out->message = "no healthy gamelogic";
        out->error_code = "NO_HEALTHY_GAMELOGIC";
        return false;
    }
    const std::string owner = CreateOwnerHint(in.preferred_owner);
    IRedisPool &redis_pool_14 = RedisPool::Instance();
    auto lease = redis_pool_14.Acquire();
    if (!lease) {
        out->message = "redis pool exhausted";
        out->error_code = "POOL_EXHAUSTED";
        return false;
    }
    const uint32_t realm = EffectiveRealmId(in.realm_id);
    const uint32_t soft = in.soft_cap > 0 ? in.soft_cap : 200;
    const uint32_t hard = in.hard_cap > 0 ? in.hard_cap : 400;
    const uint32_t max_lines = in.max_lines > 0 ? in.max_lines : 8;
    const std::string op = in.operation_id.empty() ? ("enter:" + std::to_string(in.player_id) +
                                                      ":" + std::to_string(in.map_template_id) +
                                                      ":L" + std::to_string(in.line_no))
                                                   : in.operation_id;
    std::vector<std::string> keys{LinesKey(realm, in.map_template_id), IdGenKey(),
                                  PresKey(in.player_id), OpKey(in.player_id, op)};
    std::vector<std::string> args{
        key_prefix_,
        std::to_string(realm),
        std::to_string(in.map_template_id),
        std::to_string(in.player_id),
        op,
        std::to_string(soft),
        std::to_string(hard),
        std::to_string(max_lines),
        std::to_string(in.map_instance_id),
        std::to_string(in.line_no),
        owner,
        std::to_string(NowUnixSec()),
        std::to_string(default_lease_sec_),
        HealthyOwnersCsv(),
        std::to_string(in.empty_close_delay > 0 ? in.empty_close_delay : 300),
        std::to_string(in.min_lines > 0 ? in.min_lines : 1),
        in.queue_token,
    };
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaReserveLine, keys, args, &reply) || reply.size() < 3) {
        out->message = "reserve line lua failed";
        out->error_code = "LUA_FAILED";
        return false;
    }
    if (reply[0] != "1") {
        out->message = reply.size() > 2 ? reply[2] : "rejected";
        out->error_code = reply.size() > 1 ? reply[1] : "REJECTED";
        return false;
    }
    if (!FillFromReply(reply, &out->placement)) {
        out->message = "bad placement reply";
        out->error_code = "BAD_REPLY";
        return false;
    }
    if (reply.size() > 11)
        out->occupancy = static_cast<uint32_t>(ParseU64(reply[11]));
    if (reply.size() > 12)
        out->idempotent_hit = (reply[12] == "1");
    if (out->placement.kind.empty())
        out->placement.kind = "LINE";
    out->ok = true;
    out->message = "ok";
    FireLineStatus(out->placement.realm_id, out->placement.map_template_id);
    return true;
}

bool PlacementStore::ListLines(uint32_t realm_id, uint64_t map_template_id,
                               std::vector<MapLineInfo> *out) {
    if (!out || !available_ || map_template_id == 0)
        return false;
    out->clear();
    IRedisPool &redis_pool_13 = RedisPool::Instance();
    auto lease = redis_pool_13.Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys{LinesKey(EffectiveRealmId(realm_id), map_template_id)};
    std::vector<std::string> args{key_prefix_, std::to_string(NowUnixSec())};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaListLines, keys, args, &reply))
        return false;
    for (size_t i = 0; i + 5 < reply.size(); i += 7) {
        MapLineInfo row;
        row.map_instance_id = ParseU64(reply[i]);
        row.line_no = static_cast<uint32_t>(ParseU64(reply[i + 1]));
        row.occupancy = static_cast<uint32_t>(ParseU64(reply[i + 2]));
        row.soft_cap = static_cast<uint32_t>(ParseU64(reply[i + 3]));
        row.hard_cap = static_cast<uint32_t>(ParseU64(reply[i + 4]));
        row.state = reply[i + 5];
        if (i + 6 < reply.size())
            row.owner_logic_server_id = reply[i + 6];
        out->push_back(row);
    }
    return true;
}

std::string PlacementStore::DungeonsKey(uint32_t realm, uint64_t tpl) const {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%smap:dungeons:%u:%llu", key_prefix_.c_str(), realm,
                  static_cast<unsigned long long>(tpl));
    return buf;
}

bool PlacementStore::ListDungeons(uint32_t realm_id, uint64_t map_template_id,
                                  std::vector<MapDungeonInfo> *out) {
    if (!out || !available_ || map_template_id == 0)
        return false;
    out->clear();
    IRedisPool &redis_pool_12 = RedisPool::Instance();
    auto lease = redis_pool_12.Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys{DungeonsKey(EffectiveRealmId(realm_id), map_template_id)};
    std::vector<std::string> args{key_prefix_};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaListDungeons, keys, args, &reply))
        return false;
    for (size_t i = 0; i + 5 < reply.size(); i += 7) {
        MapDungeonInfo row;
        row.map_template_id = map_template_id;
        row.map_instance_id = ParseU64(reply[i]);
        row.occupancy = static_cast<uint32_t>(ParseU64(reply[i + 1]));
        row.members_n = static_cast<uint32_t>(ParseU64(reply[i + 2]));
        row.soft_cap = static_cast<uint32_t>(ParseU64(reply[i + 3]));
        row.hard_cap = static_cast<uint32_t>(ParseU64(reply[i + 4]));
        row.state = reply[i + 5];
        if (i + 6 < reply.size())
            row.owner_logic_server_id = reply[i + 6];
        out->push_back(row);
    }
    return true;
}

bool PlacementStore::CreateDungeon(const CreateDungeonInput &in, CreateDungeonResult *out) {
    if (!out)
        return false;
    *out = CreateDungeonResult{};
    if (!available_) {
        out->message = "placement store unavailable";
        out->error_code = "UNAVAILABLE";
        return false;
    }
    if (in.player_id == 0 || in.map_template_id == 0) {
        out->message = "player_id and map_template_id required";
        out->error_code = "INVALID_ARG";
        return false;
    }
    if (!HasHealthyOwners()) {
        out->message = "no healthy gamelogic";
        out->error_code = "NO_HEALTHY_GAMELOGIC";
        return false;
    }
    const std::string owner = CreateOwnerHint(in.preferred_owner);
    IRedisPool &redis_pool_11 = RedisPool::Instance();
    auto lease = redis_pool_11.Acquire();
    if (!lease) {
        out->message = "redis pool exhausted";
        out->error_code = "POOL_EXHAUSTED";
        return false;
    }
    const uint32_t soft = in.soft_cap > 0 ? in.soft_cap : 5;
    const uint32_t hard = in.hard_cap > 0 ? in.hard_cap : 5;
    const uint32_t delay = in.empty_close_delay > 0 ? in.empty_close_delay : 30;
    const std::string op =
        in.operation_id.empty()
            ? ("dungeon:" + std::to_string(in.player_id) + ":" + std::to_string(in.map_template_id))
            : in.operation_id;
    std::ostringstream mem;
    bool first = true;
    for (uint64_t pid : in.member_player_ids) {
        if (pid == 0)
            continue;
        if (!first)
            mem << ',';
        mem << pid;
        first = false;
    }
    std::vector<std::string> keys{IdGenKey(), OpKey(in.player_id, op)};
    std::vector<std::string> args{
        key_prefix_,
        std::to_string(in.realm_id),
        std::to_string(in.map_template_id),
        std::to_string(in.player_id),
        op,
        mem.str(),
        owner,
        std::to_string(NowUnixSec()),
        std::to_string(default_lease_sec_),
        HealthyOwnersCsv(),
        std::to_string(soft),
        std::to_string(hard),
        std::to_string(delay),
    };
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaCreateDungeon, keys, args, &reply) || reply.size() < 3) {
        out->message = "create dungeon lua failed";
        out->error_code = "LUA_FAILED";
        return false;
    }
    if (reply[0] != "1") {
        out->message = reply.size() > 2 ? reply[2] : "rejected";
        out->error_code = reply.size() > 1 ? reply[1] : "REJECTED";
        return false;
    }
    if (!FillFromReply(reply, &out->placement)) {
        out->message = "bad placement reply";
        out->error_code = "BAD_REPLY";
        return false;
    }
    if (reply.size() > 12)
        out->idempotent_hit = (reply[12] == "1");
    if (out->placement.kind.empty())
        out->placement.kind = "DUNGEON";
    std::vector<std::string> members;
    if (lease->SMembers(MembersKey(out->placement.map_instance_id), &members)) {
        for (const auto &s : members)
            out->member_player_ids.push_back(ParseU64(s));
    }
    out->ok = true;
    out->message = "ok";
    return true;
}

bool PlacementStore::ReserveDungeonEnter(const ResolveOrCreateInput &in,
                                         ResolveOrCreateResult *out) {
    if (!out)
        return false;
    *out = ResolveOrCreateResult{};
    if (!available_) {
        out->message = "placement store unavailable";
        out->error_code = "UNAVAILABLE";
        return false;
    }
    if (in.player_id == 0 || in.map_instance_id == 0) {
        out->message = "player_id and map_instance_id required";
        out->error_code = "ERR_DUNGEON_CREATE_FORBIDDEN";
        return false;
    }
    IRedisPool &redis_pool_10 = RedisPool::Instance();
    auto lease = redis_pool_10.Acquire();
    if (!lease) {
        out->message = "redis pool exhausted";
        out->error_code = "POOL_EXHAUSTED";
        return false;
    }
    const std::string op = in.operation_id.empty()
                               ? ("dungeon-enter:" + std::to_string(in.player_id) + ":" +
                                  std::to_string(in.map_instance_id))
                               : in.operation_id;
    std::vector<std::string> keys{PresKey(in.player_id), OpKey(in.player_id, op)};
    std::vector<std::string> args{
        key_prefix_,
        std::to_string(in.player_id),
        op,
        std::to_string(in.map_instance_id),
        std::to_string(NowUnixSec()),
    };
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaReserveDungeon, keys, args, &reply) || reply.size() < 3) {
        out->message = "reserve dungeon lua failed";
        out->error_code = "LUA_FAILED";
        return false;
    }
    if (reply[0] != "1") {
        out->message = reply.size() > 2 ? reply[2] : "rejected";
        out->error_code = reply.size() > 1 ? reply[1] : "REJECTED";
        return false;
    }
    if (!FillFromReply(reply, &out->placement)) {
        out->message = "bad placement reply";
        out->error_code = "BAD_REPLY";
        return false;
    }
    if (reply.size() > 11)
        out->occupancy = static_cast<uint32_t>(ParseU64(reply[11]));
    if (reply.size() > 12)
        out->idempotent_hit = (reply[12] == "1");
    if (out->placement.kind.empty())
        out->placement.kind = "DUNGEON";
    out->ok = true;
    out->message = "ok";
    return true;
}

bool PlacementStore::CloseIdleInstances(int64_t now_unix, size_t limit,
                                        std::vector<uint64_t> *closed) {
    if (!available_)
        return false;
    IRedisPool &redis_pool_9 = RedisPool::Instance();
    auto lease = redis_pool_9.Acquire();
    if (!lease)
        return false;
    const int64_t now = now_unix > 0 ? now_unix : NowUnixSec();
    const size_t n = limit > 0 ? limit : 32;
    std::vector<std::string> keys{IdleKey()};
    std::vector<std::string> args{key_prefix_, std::to_string(now), std::to_string(n)};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaCloseIdle, keys, args, &reply))
        return false;
    if (closed)
        closed->clear();
    for (const auto &s : reply) {
        const uint64_t id = ParseU64(s);
        if (id == 0)
            continue;
        if (closed)
            closed->push_back(id);
        PlacementRecord rec;
        if (Get(id, &rec) && rec.map_template_id != 0)
            FireLineStatus(rec.realm_id, rec.map_template_id);
    }
    return true;
}

/** 按 kind 分派公共池/LINE/DUNGEON 或旧 Resolve；Lua 原子。 */
bool PlacementStore::ResolveOrCreate(const ResolveOrCreateInput &in, ResolveOrCreateResult *out) {
    if (in.player_id != 0) {
        if (IsDungeonKind(in.kind)) {
            if (in.map_instance_id == 0) {
                if (!out)
                    return false;
                *out = ResolveOrCreateResult{};
                out->message = "create dungeon first";
                out->error_code = "ERR_DUNGEON_CREATE_FORBIDDEN";
                return false;
            }
            return ReserveDungeonEnter(in, out);
        }
        if (IsLineKind(in.kind))
            return ReserveLine(in, out);
        return ReservePublicSlot(in, out);
    }
    if (!out)
        return false;
    *out = ResolveOrCreateResult{};
    if (!available_) {
        out->message = "placement store unavailable";
        out->error_code = "UNAVAILABLE";
        return false;
    }
    if (in.map_template_id == 0 && in.map_instance_id == 0) {
        out->message = "map_template_id or map_instance_id required";
        out->error_code = "INVALID_ARG";
        return false;
    }
    if (!HasHealthyOwners()) {
        out->message = "no healthy gamelogic";
        out->error_code = "NO_HEALTHY_GAMELOGIC";
        return false;
    }
    const std::string owner = CreateOwnerHint(in.preferred_owner);
    const std::string healthy_csv = HealthyOwnersCsv();
    IRedisPool &redis_pool_8 = RedisPool::Instance();
    auto lease = redis_pool_8.Acquire();
    if (!lease) {
        out->message = "redis pool exhausted";
        out->error_code = "POOL_EXHAUSTED";
        return false;
    }
    const std::string tpl_key = (in.force_new || in.map_instance_id != 0)
                                    ? std::string()
                                    : TplKey(in.realm_id, in.map_template_id);
    // KEYS[1] 空字符串时 Lua 仍需要占位；用 dummy 当 force_new
    std::vector<std::string> keys{
        tpl_key.empty() ? (key_prefix_ + "map:tpl:_none") : tpl_key,
        IdGenKey(),
    };
    std::vector<std::string> args{
        key_prefix_,
        std::to_string(in.realm_id),
        std::to_string(in.map_template_id),
        owner,
        std::to_string(NowUnixSec()),
        std::to_string(default_lease_sec_),
        in.force_new ? "1" : "0",
        std::to_string(in.map_instance_id),
        healthy_csv,
    };
    // force_new：Lua 里 tpl_key 仍可能 SET NX — 用 force_new=1 跳过索引
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaResolveOrCreate, keys, args, &reply) || reply.size() < 3) {
        out->message = "placement lua failed";
        out->error_code = "LUA_FAILED";
        return false;
    }
    if (reply[0] != "1") {
        out->message = reply.size() > 2 ? reply[2] : "rejected";
        out->error_code = reply.size() > 1 ? reply[1] : "REJECTED";
        return false;
    }
    if (!FillFromReply(reply, &out->placement)) {
        out->message = "bad placement reply";
        out->error_code = "BAD_REPLY";
        return false;
    }
    out->ok = true;
    out->message = "ok";
    return true;
}

bool PlacementStore::Get(uint64_t map_instance_id, PlacementRecord *out) {
    if (!available_ || !out || map_instance_id == 0)
        return false;
    IRedisPool &redis_pool_7 = RedisPool::Instance();
    auto lease = redis_pool_7.Acquire();
    if (!lease)
        return false;
    std::map<std::string, std::string> fields;
    if (!lease->HGetAll(InstKey(map_instance_id), &fields) || fields.empty())
        return false;
    out->map_instance_id = map_instance_id;
    out->realm_id = static_cast<uint32_t>(ParseU64(fields["realmId"]));
    out->map_template_id = ParseU64(fields["mapTemplateId"]);
    out->owner_logic_server_id = fields["ownerLogicServerId"];
    out->owner_epoch = ParseU64(fields["ownerEpoch"]);
    out->route_version = ParseU64(fields["routeVersion"]);
    out->state = StateFromString(fields["state"]);
    out->updated_at = ParseI64(fields["updatedAt"]);
    out->lease_until = ParseI64(fields["leaseUntil"]);
    out->kind = fields["kind"];
    out->line_no = static_cast<uint32_t>(ParseU64(fields["lineNo"]));
    out->soft_cap = static_cast<uint32_t>(ParseU64(fields["softCap"]));
    out->hard_cap = static_cast<uint32_t>(ParseU64(fields["hardCap"]));
    return true;
}

bool PlacementStore::Migrate(uint64_t map_instance_id, const std::string &new_owner,
                             uint64_t expect_epoch, const std::string &idempotency_key,
                             PlacementRecord *out, std::string *err) {
    if (!available_ || map_instance_id == 0 || new_owner.empty()) {
        if (err)
            *err = "invalid arg";
        return false;
    }
    IRedisPool &redis_pool_6 = RedisPool::Instance();
    auto lease = redis_pool_6.Acquire();
    if (!lease) {
        if (err)
            *err = "pool exhausted";
        return false;
    }
    std::vector<std::string> keys{InstKey(map_instance_id)};
    std::vector<std::string> args{new_owner, std::to_string(expect_epoch),
                                  std::to_string(NowUnixSec()), std::to_string(default_lease_sec_),
                                  idempotency_key};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaMigrate, keys, args, &reply) || reply.size() < 3) {
        if (err)
            *err = "lua failed";
        return false;
    }
    if (reply[0] != "1") {
        if (err)
            *err = reply.size() > 2 ? reply[2] : reply[1];
        return false;
    }
    PlacementRecord rec;
    if (!FillFromReply(reply, &rec)) {
        if (err)
            *err = "bad reply";
        return false;
    }
    rec.map_instance_id = map_instance_id;
    if (out)
        *out = rec;
    LOG_INFO << "PlacementStore Migrate map=" << map_instance_id << " -> " << new_owner
             << " epoch=" << rec.owner_epoch;
    return true;
}

bool PlacementStore::MarkRecovering(uint64_t map_instance_id, const std::string &reason,
                                    PlacementRecord *out) {
    (void)reason;
    if (!available_ || map_instance_id == 0)
        return false;
    IRedisPool &redis_pool_5 = RedisPool::Instance();
    auto lease = redis_pool_5.Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys{InstKey(map_instance_id)};
    std::vector<std::string> args{std::to_string(NowUnixSec())};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaMarkRecovering, keys, args, &reply) || reply.size() < 3)
        return false;
    if (reply[0] != "1")
        return false;
    PlacementRecord rec;
    if (!FillFromReply(reply, &rec))
        return false;
    rec.map_instance_id = map_instance_id;
    if (out)
        *out = rec;
    LOG_INFO << "PlacementStore RECOVERING map=" << map_instance_id;
    return true;
}

bool PlacementStore::Heartbeat(uint64_t map_instance_id, const std::string &owner, uint64_t epoch,
                               uint32_t lease_sec, int64_t *lease_until_out) {
    if (!available_ || map_instance_id == 0 || owner.empty())
        return false;
    IRedisPool &redis_pool_4 = RedisPool::Instance();
    auto lease = redis_pool_4.Acquire();
    if (!lease)
        return false;
    const int ls = lease_sec > 0 ? static_cast<int>(lease_sec) : default_lease_sec_;
    std::vector<std::string> keys{InstKey(map_instance_id)};
    std::vector<std::string> args{owner, std::to_string(epoch), std::to_string(NowUnixSec()),
                                  std::to_string(ls)};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaHeartbeat, keys, args, &reply) || reply.size() < 2)
        return false;
    if (reply[0] != "1")
        return false;
    if (lease_until_out && reply.size() > 2)
        *lease_until_out = ParseI64(reply[2]);
    return true;
}

bool PlacementStore::ExpireLeaseToRecovering(uint64_t map_instance_id, PlacementRecord *out,
                                             std::string *err) {
    if (!available_ || map_instance_id == 0) {
        if (err)
            *err = "invalid";
        return false;
    }
    IRedisPool &redis_pool_3 = RedisPool::Instance();
    auto lease = redis_pool_3.Acquire();
    if (!lease) {
        if (err)
            *err = "pool exhausted";
        return false;
    }
    std::vector<std::string> keys{InstKey(map_instance_id)};
    std::vector<std::string> args{std::to_string(NowUnixSec())};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaExpireToRecovering, keys, args, &reply) || reply.size() < 2) {
        if (err)
            *err = "lua failed";
        return false;
    }
    if (reply[0] != "1" || (reply.size() > 1 && reply[1] != "OK")) {
        if (err)
            *err = reply.size() > 2 ? reply[2] : (reply.size() > 1 ? reply[1] : "rejected");
        return false;
    }
    if (out)
        Get(map_instance_id, out);
    LOG_INFO << "PlacementStore lease expired -> RECOVERING map=" << map_instance_id;
    return true;
}

bool PlacementStore::ScanRecoveryCandidates(std::string *cursor, size_t count,
                                            std::vector<uint64_t> *expired_ready,
                                            std::vector<uint64_t> *recovering) {
    if (!available_ || !cursor || !expired_ready || !recovering)
        return false;
    expired_ready->clear();
    recovering->clear();
    IRedisPool &redis_pool_2 = RedisPool::Instance();
    auto lease = redis_pool_2.Acquire();
    if (!lease)
        return false;
    const std::string match = key_prefix_ + "map:inst:*";
    const char *scan_lua = R"LUA(
local cursor = ARGV[1]
local match = ARGV[2]
local cnt = tonumber(ARGV[3]) or 32
local now = tonumber(ARGV[4])
local r = redis.call('SCAN', cursor, 'MATCH', match, 'COUNT', cnt)
local nextc = r[1]
local keys = r[2]
local out = {nextc}
for _, k in ipairs(keys) do
  local state = redis.call('HGET', k, 'state') or ''
  local lease_until = tonumber(redis.call('HGET', k, 'leaseUntil') or '0') or 0
  local mid = redis.call('HGET', k, 'mapInstanceId') or string.match(k, '(%d+)$') or '0'
  if state == 'READY' and lease_until > 0 and lease_until <= now then
    out[#out + 1] = 'E:' .. mid
  elseif state == 'RECOVERING' then
    out[#out + 1] = 'R:' .. mid
  end
end
return out
)LUA";
    std::vector<std::string> keys;
    std::vector<std::string> args{*cursor, match, std::to_string(count > 0 ? count : 32),
                                  std::to_string(NowUnixSec())};
    std::vector<std::string> reply;
    if (!lease->Eval(scan_lua, keys, args, &reply) || reply.empty())
        return false;
    *cursor = reply[0];
    for (size_t i = 1; i < reply.size(); ++i) {
        const std::string &t = reply[i];
        if (t.size() < 3)
            continue;
        const uint64_t id = ParseU64(t.substr(2));
        if (id == 0)
            continue;
        if (t[0] == 'E')
            expired_ready->push_back(id);
        else if (t[0] == 'R')
            recovering->push_back(id);
    }
    return true;
}

std::string PlacementStore::PickHealthyOwner(const std::string &exclude) const {
    const auto owners = OwnersForPick();
    if (owners.empty())
        return {};
    std::lock_guard<std::mutex> lk(cfg_mu_);
    for (size_t i = 0; i < owners.size(); ++i) {
        const size_t idx = (rr_ + i) % owners.size();
        if (owners[idx] != exclude)
            return owners[idx];
    }
    return {};
}

void PlacementStore::AppendAudit(uint64_t map_instance_id, const std::string &event,
                                 const std::string &old_owner, const std::string &new_owner,
                                 uint64_t old_epoch, uint64_t new_epoch,
                                 const std::string &reason) {
    if (!available_)
        return;
    IRedisPool &redis_pool_1 = RedisPool::Instance();
    auto lease = redis_pool_1.Acquire();
    if (!lease)
        return;
    std::ostringstream oss;
    oss << NowUnixSec() << '|' << map_instance_id << '|' << event << '|' << old_owner << "->"
        << new_owner << "|epoch=" << old_epoch << "->" << new_epoch << '|' << reason;
    const std::string key = key_prefix_ + "map:audit";
    const char *lua = R"LUA(
redis.call('LPUSH', KEYS[1], ARGV[1])
redis.call('LTRIM', KEYS[1], 0, 999)
redis.call('EXPIRE', KEYS[1], 604800)
return {'1'}
)LUA";
    std::vector<std::string> keys{key};
    std::vector<std::string> args{oss.str()};
    std::vector<std::string> reply;
    lease->Eval(lua, keys, args, &reply);
    LOG_INFO << "PlacementAudit " << oss.str();
}
