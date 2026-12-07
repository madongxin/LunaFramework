/**
 * @file PlacementStoreLine.cpp
 * @brief 地图分线占位（ReserveLine / SwitchLine / ListLines / EnqueueMap / Drain）
 */

#include "PlacementStore.h"
#include "PlacementStoreInternal.h"

#include "Logging.h"
#include "RedisPool.h"

#include <cstdio>
#include <vector>

using namespace placement_store_internal;
using namespace placement_store_lua;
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
