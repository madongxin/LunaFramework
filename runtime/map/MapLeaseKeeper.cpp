/**
 * @file MapLeaseKeeper.cpp
 * @brief MapLeaseKeeper 实现：Tick 内 HeartbeatOwner 续租，失败则 Release
 */

#include "MapLeaseKeeper.h"

#include "Logging.h"
#include "MapInstanceRegistry.h"

#include "MapRuntime.h"
#include "PlacementStore.h"

MapLeaseKeeper &MapLeaseKeeper::Instance() {
    static MapLeaseKeeper g;
    return g;
}

void MapLeaseKeeper::SetRemoteHeartbeat(RemoteReadyFn ready_fn,
                                        RemoteHeartbeatFn heartbeat_fn) {
    std::lock_guard<std::mutex> lk(remote_mu_);
    remote_ready_ = std::move(ready_fn);
    remote_heartbeat_ = std::move(heartbeat_fn);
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
    RemoteReadyFn remote_ready;
    RemoteHeartbeatFn remote_heartbeat;
    {
        std::lock_guard<std::mutex> lk(remote_mu_);
        remote_ready = remote_ready_;
        remote_heartbeat = remote_heartbeat_;
    }
    if (remote_ready && remote_heartbeat && remote_ready()) {
        for (const auto &p : owned) {
            // 空地图不续租，释放本地 Claim，避免 load 下心跳风暴拖垮 lease
            if (MapInstanceRegistry::Instance().PlayerCount(p.first) == 0) {
                MapInstanceRegistry::Instance().Release(p.first);
                continue;
            }
            PlacementRecord rec;
            if (PlacementStore::Instance().Available() &&
                PlacementStore::Instance().Get(p.first, &rec) &&
                (rec.state == PlacementState::Closed ||
                 (!rec.owner_logic_server_id.empty() && rec.owner_logic_server_id != owner))) {
                MapRuntime::Instance().Unload(p.first);
                MapInstanceRegistry::Instance().Release(p.first);
                continue;
            }
            int64_t until = 0;
            if (!remote_heartbeat(p.first, owner, p.second, lease_sec_, &until)) {
                LOG_WARN << "MapLeaseKeeper: heartbeat failed map=" << p.first
                         << " epoch=" << p.second << " -> Release";
                MapRuntime::Instance().Unload(p.first);
                MapInstanceRegistry::Instance().Release(p.first);
                continue;
            }
            if (until > 0)
                MapInstanceRegistry::Instance().SetLeaseUntil(p.first, until);
        }
        return;
    }
    if (PlacementStore::Instance().Available()) {
        for (const auto &p : owned) {
            if (MapInstanceRegistry::Instance().PlayerCount(p.first) == 0) {
                MapInstanceRegistry::Instance().Release(p.first);
                continue;
            }
            PlacementRecord rec;
            if (PlacementStore::Instance().Get(p.first, &rec) &&
                (rec.state == PlacementState::Closed ||
                 (!rec.owner_logic_server_id.empty() && rec.owner_logic_server_id != owner))) {
                MapRuntime::Instance().Unload(p.first);
                MapInstanceRegistry::Instance().Release(p.first);
                continue;
            }
            int64_t until = 0;
            if (!PlacementStore::Instance().Heartbeat(p.first, owner, p.second, lease_sec_,
                                                      &until)) {
                LOG_WARN << "MapLeaseKeeper: local Placement heartbeat failed map=" << p.first
                         << " -> Release";
                MapRuntime::Instance().Unload(p.first);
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
