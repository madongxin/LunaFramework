#pragma once

/**
 * @file PlacementStoreInternal.h
 * @brief PlacementStore 各实现翻译单元共用的辅助函数（仅限 game/placement/ 内部包含）
 */

#include "PlacementStore.h"
#include "PlacementStoreLua.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace placement_store_internal {

inline int64_t NowUnixSec() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

inline uint64_t ParseU64(const std::string &s) {
    return static_cast<uint64_t>(std::strtoull(s.c_str(), nullptr, 10));
}

inline uint32_t EffectiveRealmId(uint32_t realm_id) { return realm_id == 0 ? 1u : realm_id; }

inline int64_t ParseI64(const std::string &s) {
    return static_cast<int64_t>(std::strtoll(s.c_str(), nullptr, 10));
}

inline bool FillFromReply(const std::vector<std::string> &r, PlacementRecord *out) {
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

}  // namespace placement_store_internal
