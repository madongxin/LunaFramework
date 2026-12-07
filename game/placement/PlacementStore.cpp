/**
 * @file PlacementStore.cpp
 * @brief 地图占位核心（初始化、租约、公共池、迁移、审计）
 */

#include "PlacementStore.h"
#include "PlacementStoreInternal.h"
#include "LockWaitProbe.h"

#include "HealthyLogicSnapshot.h"
#include "Logging.h"
#include "RedisPool.h"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <sstream>
#include <utility>
#include <vector>

using namespace placement_store_internal;
using namespace placement_store_lua;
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
    available_ = RedisPool::Instance().ready();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return;
    std::ostringstream oss;
    oss << NowUnixSec() << '|' << map_instance_id << '|' << event << '|' << old_owner << "->"
        << new_owner << "|epoch=" << old_epoch << "->" << new_epoch << '|' << reason;
    const std::string key = key_prefix_ + "map:audit";
        std::vector<std::string> keys{key};
    std::vector<std::string> args{oss.str()};
    std::vector<std::string> reply;
    lease->Eval(kLuaAuditPush, keys, args, &reply);
    LOG_INFO << "PlacementAudit " << oss.str();
}
