/**
 * @file MapRuntime.cpp
 * @brief MapRuntime：实例注册、锁与测试时钟
 */

#include "MapRuntime.h"
#include "LockWaitProbe.h"
#include "TimeNow.h"
#include "MapRuntimeInternal.h"
#include "AoiEvidence.h"
#include "OpsMetrics.h"
#include "ServerStats.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

using namespace map_runtime_internal;

MapRuntime &MapRuntime::Instance() {
    static MapRuntime g;
    static int wired = (OpsMetrics::SetMapEntityCount(&MapEntityCountForMetrics),
                        OpsMetrics::SetAoiMotionSampler(&SampleAoiMotion), 0);
    (void)wired;
    return g;
}

void MapRuntime::CopyMotionCounts(int64_t *moving, int64_t *stationary) const {
    std::vector<std::shared_ptr<InstanceState>> maps;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto &kv : maps_) {
            if (kv.second)
                maps.push_back(kv.second);
        }
    }
    const int64_t now = NowMs();
    int64_t mv = 0;
    int64_t stn = 0;
    for (const auto &st : maps) {
        auto lock = LockInst(st);
        for (const auto &kv : st->entities) {
            if (!kv.second.connected)
                continue;
            const float gx = kv.second.x - kv.second.PresentedX();
            const float gz = kv.second.z - kv.second.PresentedZ();
            const bool gliding = kv.second.aoi_live && (gx * gx + gz * gz) >= 0.16f;
            if (gliding || (kv.second.last_displace_ms > 0 && now >= kv.second.last_displace_ms &&
                            now - kv.second.last_displace_ms < 5000))
                ++mv;
            else
                ++stn;
        }
    }
    if (moving)
        *moving = mv;
    if (stationary)
        *stationary = stn;
}

void MapRuntime::SetViewRadiusCells(int n) {
    if (n >= 0)
        view_radius_ = n;
}

void MapRuntime::SetMaxVisible(int n) {
    if (n < 1)
        n = 1;
    if (n > 200)
        n = 200;
    max_visible_ = n;
}

int MapRuntime::ResolvedRadius(const InstanceState &st) const {
    return st.view_radius >= 0 ? st.view_radius : view_radius_;
}

void MapRuntime::InstLock::Release() noexcept {
    if (!live_)
        return;
    live_ = false;
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - held_at_)
                        .count();
    ServerStats::aoi_lock_hold_us_sum.fetch_add(static_cast<uint64_t>(us < 0 ? 0 : us),
                                                std::memory_order_relaxed);
    if (AoiInMoveTiming())
        AoiNoteMoveStage(AoiMoveStage::LockHold, us < 0 ? 0 : us, false, false);
    if (lk_.owns_lock())
        lk_.unlock();
}

MapRuntime::InstLock::InstLock(std::unique_lock<std::mutex> lk)
    : lk_(std::move(lk))
    , held_at_(std::chrono::steady_clock::now())
    , live_(lk_.owns_lock()) {}

MapRuntime::InstLock::InstLock(InstLock &&o) noexcept
    : lk_(std::move(o.lk_))
    , held_at_(o.held_at_)
    , live_(o.live_) {
    o.live_ = false;
}

MapRuntime::InstLock &MapRuntime::InstLock::operator=(InstLock &&o) noexcept {
    if (this != &o) {
        Release();
        lk_ = std::move(o.lk_);
        held_at_ = o.held_at_;
        live_ = o.live_;
        o.live_ = false;
    }
    return *this;
}

MapRuntime::InstLock::~InstLock() { Release(); }

MapRuntime::InstLock MapRuntime::LockInst(const std::shared_ptr<InstanceState> &st) const {
    const auto t0 = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lk(st->mu);
    const auto waited = std::chrono::steady_clock::now();
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(waited - t0).count();
    ServerStats::aoi_lock_wait_us_sum.fetch_add(static_cast<uint64_t>(us < 0 ? 0 : us),
                                                std::memory_order_relaxed);
    ServerStats::aoi_lock_samples.fetch_add(1, std::memory_order_relaxed);
    if (AoiInMoveTiming())
        AoiNoteMoveStage(AoiMoveStage::LockWait, us < 0 ? 0 : us, false, false);
    return InstLock(std::move(lk));
}

bool MapRuntime::PublishPlayer(uint64_t player_id, uint64_t map_instance_id,
                               const std::shared_ptr<InstanceState> &st) {
    luna::base::LockWaitProbe probe("map_runtime_mu");
    std::lock_guard<std::mutex> reg(mu_);
    auto it = maps_.find(map_instance_id);
    if (it == maps_.end() || it->second != st || st->unloaded)
        return false;
    player_map_[player_id] = map_instance_id;
    return true;
}

void MapRuntime::RetireIfEmpty(uint64_t map_instance_id, const std::shared_ptr<InstanceState> &st) {
    if (!st)
        return;
    std::lock_guard<std::mutex> reg(mu_);
    auto it = maps_.find(map_instance_id);
    if (it == maps_.end() || it->second != st)
        return;
    if (st->entity_count.load(std::memory_order_relaxed) != 0)
        return;
    maps_.erase(it);
}

namespace {
std::atomic<int64_t> g_debug_now_ms{0};
}

void MapRuntime::SetNowMsForTest(int64_t ms) {
    g_debug_now_ms.store(ms, std::memory_order_relaxed);
}

int64_t MapRuntime::NowMs() {
    const int64_t forced = g_debug_now_ms.load(std::memory_order_relaxed);
    if (forced > 0)
        return forced;
    return SteadyNowMs();
}

void MapRuntime::ClearForTest() {
    SetNowMsForTest(0);
    std::vector<std::shared_ptr<InstanceState>> all;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto &kv : maps_)
            all.push_back(kv.second);
        maps_.clear();
        player_map_.clear();
    }
    for (auto &st : all) {
        if (!st)
            continue;
        auto inst = LockInst(st);
        st->unloaded = true;
        st->entities.clear();
        st->cells.clear();
        st->visible_targets.clear();
        st->watchers.clear();
        {
            std::vector<std::pair<uint64_t, uint64_t>> queued;
            for (const auto &sk : st->leave_again)
                for (const auto &vk : sk.second)
                    queued.emplace_back(vk.first, sk.first);
            for (const auto &row : queued)
                DropPendingLeave(st.get(), row.first, row.second,
                                 AoiLeaveDropReason::ViewerOffline);
        }
        st->leave_again.clear();
        st->leave_backoff.clear();
        st->enter_again.clear();
        st->notified.clear();
        st->last_left_ms.clear();
        st->entity_count.store(0, std::memory_order_relaxed);
    }
}
