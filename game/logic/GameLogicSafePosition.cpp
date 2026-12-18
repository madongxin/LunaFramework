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
#include "SafeWriteMetrics.h"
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
    // 0 恢复原距离触发策略。正常移动即使跨过距离阈值也要满足最小间隔。
    const int64_t minimum = EnvBoundedInt("LUNASERVER_SAFE_POS_MIN_MS", 2000, 0, 120000);
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto &slot = last_safe_[player_id];
        slot.map_instance_id = map_instance_id;
        if (tpl != 0)
            slot.map_template_id = tpl;
        float dist_from_persisted = 0.0f;
        const bool changed = SafePositionThrottle::HasChangedSincePersist(
            slot.has_persisted, slot.persisted_map_template_id, slot.persisted_x, slot.persisted_y,
            slot.persisted_z, slot.map_template_id, e.x, e.y, e.z, 0.05f, &dist_from_persisted);
        slot.x = e.x;
        slot.y = e.y;
        slot.z = e.z;
        slot.yaw = e.yaw;
        // 非强制保存且相对上次成功落库位置无实质位移（< 5cm）时，不标脏、不写库。
        if (!force && !changed) {
            safe_write::stationary_skipped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        slot.dirty = true;
        ++slot.throttle.revision;
        if (!force &&
            !slot.throttle.Reserve(NowMs(), flush_ms, minimum, dist_from_persisted >= flush_dist))
            return;
    }
    // 权威坐标已经写进 MapRuntime。节流落库走 RPC 工作线程池，避免同步 GameDB 占住这条线的 MoveRsp。
    if (!force) {
        if (RpcWorkerPool::Instance().TryPost([player_id] {
                auto &logic = GameLogic::Instance();
                for (;;) {
                    logic.FlushLastSafe(player_id, "throttle");
                    std::lock_guard<std::mutex> lk(logic.mu_);
                    auto &slot = logic.last_safe_.at(player_id);
                    // 在途旧写与进图交错时，进图已把时间置零，补刷新图一次。
                    if (slot.dirty && slot.throttle.last_flush_ms == 0) {
                        slot.throttle.last_flush_ms = NowMs();
                        continue;
                    }
                    slot.throttle.queued = false;
                    break;
                }
            })) {
            OpsMetrics::Instance().IncSafePosDeferred();
            return;
        }
        OpsMetrics::Instance().IncSafePosDeferFail();
        std::lock_guard<std::mutex> lk(mu_);
        last_safe_.at(player_id).throttle.Reject();
        return;
    }
    FlushLastSafe(player_id, "force");
}

void GameLogic::FlushLastSafe(uint64_t player_id, const char *reason) {
    std::shared_ptr<std::mutex> writer;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = last_safe_.find(player_id);
        if (it == last_safe_.end())
            return;
        if (!it->second.writer)
            it->second.writer = std::make_shared<std::mutex>();
        writer = it->second.writer;
    }
    // 取到写权后才复制快照，避免迟到的普通任务把强制保存的位置写回旧值。
    std::lock_guard<std::mutex> serialize(*writer);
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
        safe_write::Attempt(reason);
        const bool saved = BrpcGameDbRepository::Instance().SaveLastSafePosition(
            pos, 0, &ver, &skipped, &err);
        safe_write::Result(saved, skipped);
        if (saved && !skipped) {
            std::lock_guard<std::mutex> lk(mu_);
            auto &slot = last_safe_[player_id];
            slot.has_persisted = true;
            slot.persisted_map_template_id = mem.map_template_id;
            slot.persisted_x = mem.x;
            slot.persisted_y = mem.y;
            slot.persisted_z = mem.z;
            // RPC 期间可能已有新坐标；历史完成不能清掉新版本的 dirty。
            if (slot.throttle.CanClear(mem.throttle.revision)) {
                slot.position_version = ver;
                slot.throttle.last_flush_ms = NowMs();
                slot.dirty = false;
            }
            return;
        }
        if (!err.empty())
            LOG_WARN << "FlushLastSafe failed player=" << player_id << " err=" << err;
    }
    std::lock_guard<std::mutex> lk(mu_);
    auto &slot = last_safe_.at(player_id);
    if (slot.throttle.CanClear(mem.throttle.revision))
        slot.throttle.last_flush_ms = NowMs();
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
