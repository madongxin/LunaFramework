/**
 * @file PlacementStoreDungeon.cpp
 * @brief 副本实例占位（CreateDungeon / ReserveDungeonEnter / ListDungeons / CloseIdleInstances）
 */

#include "PlacementStore.h"
#include "PlacementStoreInternal.h"

#include "Logging.h"
#include "RedisPool.h"

#include <cstdio>
#include <sstream>
#include <vector>

using namespace placement_store_internal;
using namespace placement_store_lua;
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
