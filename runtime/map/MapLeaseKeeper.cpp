/**
 * @file MapLeaseKeeper.cpp
 * @brief MapLeaseKeeper 实现：Tick 内 HeartbeatOwner 续租，失败则 Release
 */

#include "MapLeaseKeeper.h"

#include "Logging.h"
#include "MapInstanceRegistry.h"

#include "SessionRpcClient.h"
#include "MapRuntime.h"
#include "PlacementStore.h"

MapLeaseKeeper &MapLeaseKeeper::Instance() {
    static MapLeaseKeeper g;
    return g;
}

void MapLeaseKeeper::SetLeaseSec(uint32_t sec) {
    if (sec > 0)
        lease_sec_ = sec;
}

void MapLeaseKeeper::Tick() {
    const size_t expired = MapInstanceRegistry::Instance().ReleaseExpired();
    if (expired > 0)
        LOG_WARN << "MapLeaseKeeper: released expired local maps n=" << expired;

    const auto owned = MapInstanceRegistry::Instance().ListOwned();
    if (owned.empty())
        return;

    const std::string owner = MapInstanceRegistry::Instance().local_instance_id();
    if (SessionRpcClient::Instance().ready()) {
        for (const auto &p : owned) {
            // 空地图不续租，释放本地 Claim，避免 load 下心跳风暴拖垮 lease
            if (MapInstanceRegistry::Instance().PlayerCount(p.first) == 0) {
                MapInstanceRegistry::Instance().Release(p.first);
                continue;
            }
            PlacementRecord rec;
            IPlacementStore &placement_5 = PlacementStore::Instance();
                IPlacementStore &placement_4 = PlacementStore::Instance();
            if (placement_5.Available() &&
                placement_4.Get(p.first, &rec) &&
                (rec.state == PlacementState::Closed ||
                 (!rec.owner_logic_server_id.empty() && rec.owner_logic_server_id != owner))) {
                IMapRuntime &map_runtime_4 = MapRuntime::Instance();
                map_runtime_4.Unload(p.first);
                MapInstanceRegistry::Instance().Release(p.first);
                continue;
            }
            int64_t until = 0;
            if (!SessionRpcClient::Instance().HeartbeatOwner(p.first, owner, p.second, lease_sec_,
                                                             &until)) {
                LOG_WARN << "MapLeaseKeeper: heartbeat failed map=" << p.first
                         << " epoch=" << p.second << " -> Release";
                IMapRuntime &map_runtime_3 = MapRuntime::Instance();
                map_runtime_3.Unload(p.first);
                MapInstanceRegistry::Instance().Release(p.first);
                continue;
            }
            if (until > 0)
                MapInstanceRegistry::Instance().SetLeaseUntil(p.first, until);
        }
        return;
    }
    IPlacementStore &placement_3 = PlacementStore::Instance();
    if (placement_3.Available()) {
        for (const auto &p : owned) {
            if (MapInstanceRegistry::Instance().PlayerCount(p.first) == 0) {
                MapInstanceRegistry::Instance().Release(p.first);
                continue;
            }
            PlacementRecord rec;
            IPlacementStore &placement_2 = PlacementStore::Instance();
            if (placement_2.Get(p.first, &rec) &&
                (rec.state == PlacementState::Closed ||
                 (!rec.owner_logic_server_id.empty() && rec.owner_logic_server_id != owner))) {
                IMapRuntime &map_runtime_2 = MapRuntime::Instance();
                map_runtime_2.Unload(p.first);
                MapInstanceRegistry::Instance().Release(p.first);
                continue;
            }
            int64_t until = 0;
            IPlacementStore &placement_1 = PlacementStore::Instance();
            if (!placement_1.Heartbeat(p.first, owner, p.second, lease_sec_,
                                                      &until)) {
                LOG_WARN << "MapLeaseKeeper: local Placement heartbeat failed map=" << p.first
                         << " -> Release";
                IMapRuntime &map_runtime_1 = MapRuntime::Instance();
                map_runtime_1.Unload(p.first);
                MapInstanceRegistry::Instance().Release(p.first);
                continue;
            }
            if (until > 0)
                MapInstanceRegistry::Instance().SetLeaseUntil(p.first, until);
        }
        return;
    }
    (void)owner;
}
