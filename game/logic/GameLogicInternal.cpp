/**
 * @file GameLogicInternal.cpp
 * @brief 游戏逻辑共用时钟、地图归属查询及写入校验。
 */

#include "GameLogicInternal.h"
#include "CombatWorld.h"
#include "MapInstanceRegistry.h"
#include "MapRuntime.h"
#include "PlacementAuthority.h"
#include "SceneKind.h"
#include "SessionRpcClient.h"
#include "TimeNow.h"
#include "session.pb.h"

#include <cstdint>
#include <string>

namespace gamelogic_internal {

int64_t NowMs() { return SteadyNowMs(); }

bool FetchAuthorityPlacement(uint64_t map_instance_id, PlacementRecord *out, std::string *err) {
    if (!out || map_instance_id == 0) {
        if (err)
            *err = "ERR_INVALID_MAP";
        return false;
    }
    if (PlacementStore::Instance().Available() &&
        PlacementStore::Instance().Get(map_instance_id, out)) {
        if (out->state == PlacementState::Closed) {
            MapRuntime::Instance().Unload(map_instance_id);
            combat::CombatWorld::Instance().UnloadMap(map_instance_id);
            if (err)
                *err = IsDungeonKind(out->kind) ? "ERR_DUNGEON_NOT_FOUND" : "ERR_MAP_NOT_READY";
            return false;
        }
        return true;
    }
    if (SessionRpcClient::Instance().ready()) {
        sess::GetPlacementResponse grsp;
        if (SessionRpcClient::Instance().GetPlacement(map_instance_id, &grsp) && grsp.ok() &&
            grsp.has_placement()) {
            const auto &p = grsp.placement();
            out->realm_id = p.realm_id();
            out->map_template_id = p.map_template_id();
            out->map_instance_id = p.map_instance_id();
            out->owner_logic_server_id = p.owner_logic_server_id();
            out->owner_epoch = p.owner_epoch();
            out->route_version = p.route_version();
            out->state = PlacementStore::StateFromString(p.state());
            out->updated_at = p.updated_at();
            out->lease_until = p.lease_until();
            out->kind = p.kind();
            if (out->state == PlacementState::Closed) {
                MapRuntime::Instance().Unload(map_instance_id);
                combat::CombatWorld::Instance().UnloadMap(map_instance_id);
                if (err)
                    *err = IsDungeonKind(out->kind) ? "ERR_DUNGEON_NOT_FOUND" : "ERR_MAP_NOT_READY";
                return false;
            }
            return true;
        }
    }
    if (err)
        *err = "ERR_PLACEMENT_NOT_FOUND";
    return false;
}

bool ValidateLocalAuthorityWrite(const PlacementRecord &auth, uint64_t req_epoch,
                                 uint64_t req_route_ver, std::string *err_code,
                                 bool require_complete_fence) {
    return ValidateAuthorityWrite(auth, req_epoch, req_route_ver,
                                  MapInstanceRegistry::Instance().local_instance_id(), err_code, 0,
                                  require_complete_fence);
}

}  // namespace gamelogic_internal
