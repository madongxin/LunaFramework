/**
 * @file GameLogicSafePosition.cpp
 * @brief 安全位置的内存记录、延迟保存及强制刷写。
 */

#include "GameLogicInternal.h"
#include "BrpcGameDbRepository.h"
#include "GameLogicEnvConfig.h"
#include "Logging.h"
#include "MapCatalog.h"
#include "MapInstanceRegistry.h"
#include "MapRuntime.h"
#include "MapStaticData.h"
#include "OpsMetrics.h"
#include "RpcWorkerPool.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

void GameLogic::MaybePersistLastSafe(uint64_t player_id, const MapEntity &e,
                                     uint64_t map_instance_id, bool force) {
    const uint64_t tpl = MapInstanceRegistry::Instance().TemplateId(map_instance_id);
    auto static_data = MapCatalog::Instance().Get(tpl);
    if (!static_data || !static_data->InBounds(e.x, e.y, e.z) || !static_data->IsWalkable(e.x, e.z))
        return;
    int64_t flush_ms = 5000;
    float flush_dist = 4.f;
    SafePosFlushMsFromEnv(&flush_ms);
    SafePosFlushDistFromEnv(&flush_dist);
    LastSafeMem mem;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto &slot = last_safe_[player_id];
        slot.map_instance_id = map_instance_id;
        if (tpl != 0)
            slot.map_template_id = tpl;
        const float dx = e.x - slot.x, dy = e.y - slot.y, dz = e.z - slot.z;
        const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        slot.x = e.x;
        slot.y = e.y;
        slot.z = e.z;
        slot.yaw = e.yaw;
        slot.dirty = true;
        const int64_t now = NowMs();
        if (!force && slot.last_flush_ms != 0 && (now - slot.last_flush_ms) < flush_ms &&
            dist < flush_dist)
            return;
        if (!force)
            slot.last_flush_ms = now;
        mem = slot;
    }
    (void)mem;
    // 权威坐标已经写进 MapRuntime。节流落库走 RPC 工作线程池，避免同步 GameDB 占住这条线的 MoveRsp。
    if (!force) {
        if (RpcWorkerPool::Instance().TryPost([player_id] {
                GameLogic::Instance().FlushLastSafe(player_id, "throttle");
            })) {
            OpsMetrics::Instance().IncSafePosDeferred();
            return;
        }
        OpsMetrics::Instance().IncSafePosDeferFail();
        std::lock_guard<std::mutex> lk(mu_);
        last_safe_[player_id].last_flush_ms = 0;
        return;
    }
    FlushLastSafe(player_id, force ? "force" : "throttle");
}

void GameLogic::FlushLastSafe(uint64_t player_id, const char *reason) {
    LastSafeMem mem;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = last_safe_.find(player_id);
        if (it == last_safe_.end() || !it->second.dirty || it->second.map_template_id == 0)
            return;
        mem = it->second;
    }
    if (BrpcGameDbRepository::Instance().started()) {
        BrpcGameDbRepository::LastSafePos pos;
        pos.player_id = player_id;
        pos.realm_id = mem.realm_id;
        pos.map_template_id = mem.map_template_id;
        pos.x = mem.x;
        pos.y = mem.y;
        pos.z = mem.z;
        pos.yaw = mem.yaw;
        uint64_t ver = 0;
        bool skipped = false;
        std::string err;
        if (BrpcGameDbRepository::Instance().SaveLastSafePosition(pos, 0, &ver, &skipped, &err) &&
            !skipped) {
            std::lock_guard<std::mutex> lk(mu_);
            auto &slot = last_safe_[player_id];
            slot.position_version = ver;
            slot.last_flush_ms = NowMs();
            slot.dirty = false;
            return;
        }
        if (!err.empty())
            LOG_WARN << "FlushLastSafe failed player=" << player_id << " err=" << err;
    }
    std::lock_guard<std::mutex> lk(mu_);
    last_safe_[player_id].last_flush_ms = NowMs();
}

void GameLogic::FlushAllLastSafe(const char *reason) {
    std::vector<uint64_t> ids = MapRuntime::Instance().ListPlayers();
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto &kv : last_safe_) {
            if (kv.second.dirty)
                ids.push_back(kv.first);
        }
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    for (uint64_t pid : ids) {
        MapEntity self;
        uint64_t mid = 0;
        if (MapRuntime::Instance().SnapshotView(pid, &self, nullptr, &mid))
            MaybePersistLastSafe(pid, self, mid, true);
        else
            FlushLastSafe(pid, reason);
    }
}
