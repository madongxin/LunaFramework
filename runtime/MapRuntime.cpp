/**
 * @file MapRuntime.cpp
 * @brief MapRuntime 核心：实例注册、格子/兴趣同步、查询与测试辅助
 */

#include "MapRuntime.h"
#include "LockWaitProbe.h"
#include "TimeNow.h"
#include "MapRuntimeInternal.h"

#include "AoiEvidence.h"
#include "AoiFanoutV2.h"
#include "AoiLeaveReason.h"
#include "AoiMembership.h"
#include "Logging.h"
#include "MoveSendConfig.h"
#include "OpsMetrics.h"
#include "ServerStats.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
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

uint64_t MapRuntime::CellKey(int cx, int cz) {
    return (static_cast<uint64_t>(static_cast<uint32_t>(cx)) << 32) | static_cast<uint32_t>(cz);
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

void MapRuntime::PlaceInCell(InstanceState *st, const MapEntity &e) {
    if (!st || !st->data)
        return;
    int cx = 0, cz = 0;
    st->data->WorldToAoiCell(e.PresentedX(), e.PresentedZ(), &cx, &cz);
    auto &cell = st->cells[CellKey(cx, cz)];
    if (cell.insert(e.player_id).second)
        ++st->cell_epoch;
}

void MapRuntime::RemoveFromCell(InstanceState *st, const MapEntity &e) {
    if (!st || !st->data)
        return;
    int cx = 0, cz = 0;
    st->data->WorldToAoiCell(e.PresentedX(), e.PresentedZ(), &cx, &cz);
    auto it = st->cells.find(CellKey(cx, cz));
    if (it == st->cells.end())
        return;
    if (it->second.erase(e.player_id) != 0)
        ++st->cell_epoch;
    if (it->second.empty())
        st->cells.erase(it);
}

std::unordered_set<uint64_t> MapRuntime::VisibleIds(const InstanceState &st,
                                                    const MapEntity &e) const {
    const auto t0 = std::chrono::steady_clock::now();
    const size_t cap = static_cast<size_t>(st.max_visible > 0 ? st.max_visible : max_visible_);
    struct Cand {
        uint64_t id = 0;
        float d2 = 0.f;
    };
    std::vector<Cand> cands;
    if (!st.data)
        return {};
    int cx = 0, cz = 0;
    st.data->WorldToAoiCell(e.PresentedX(), e.PresentedZ(), &cx, &cz);
    const int r = ResolvedRadius(st);
    for (int dx = -r; dx <= r; ++dx) {
        for (int dz = -r; dz <= r; ++dz) {
            auto it = st.cells.find(CellKey(cx + dx, cz + dz));
            if (it == st.cells.end())
                continue;
            for (uint64_t pid : it->second) {
                if (pid == e.player_id)
                    continue;
                auto eit = st.entities.find(pid);
                if (eit == st.entities.end() || !eit->second.connected)
                    continue;
                const float ddx = eit->second.PresentedX() - e.PresentedX();
                const float ddz = eit->second.PresentedZ() - e.PresentedZ();
                cands.push_back(Cand{pid, ddx * ddx + ddz * ddz});
            }
        }
    }
    ServerStats::aoi_candidate_sum.fetch_add(cands.size(), std::memory_order_relaxed);
    ServerStats::aoi_candidate_count.fetch_add(1, std::memory_order_relaxed);
    if (cands.size() > cap) {
        std::nth_element(cands.begin(), cands.begin() + static_cast<std::ptrdiff_t>(cap),
                         cands.end(), [](const Cand &a, const Cand &b) {
                             if (a.d2 < b.d2)
                                 return true;
                             if (b.d2 < a.d2)
                                 return false;
                             return a.id < b.id;
                         });
        cands.resize(cap);
    }
    ServerStats::aoi_selected_sum.fetch_add(cands.size(), std::memory_order_relaxed);
    const auto us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    ServerStats::ObserveAoiQueryUs(static_cast<uint64_t>(us < 0 ? 0 : us));
    std::unordered_set<uint64_t> out;
    out.reserve(cands.size());
    for (const auto &c : cands)
        out.insert(c.id);
    return out;
}

std::vector<uint64_t> MapRuntime::NeighborhoodIdsRadius(const InstanceState &st, float x, float z,
                                                        int radius) const {
    std::vector<uint64_t> ids;
    if (!st.data || radius < 0)
        return ids;
    int cx = 0, cz = 0;
    st.data->WorldToAoiCell(x, z, &cx, &cz);
    for (int dz = -radius; dz <= radius; ++dz) {
        for (int dx = -radius; dx <= radius; ++dx) {
            const uint64_t key = CellKey(cx + dx, cz + dz);
            auto cit = st.cells.find(key);
            if (cit == st.cells.end())
                continue;
            for (uint64_t pid : cit->second)
                ids.push_back(pid);
        }
    }
    return ids;
}

std::vector<uint64_t> MapRuntime::NeighborhoodIds(const InstanceState &st, float x, float z) const {
    return NeighborhoodIdsRadius(st, x, z, ResolvedRadius(st));
}

bool MapRuntime::InCellRadius(const InstanceState &st, float x0, float z0, float x1, float z1,
                              int radius) const {
    if (!st.data || radius < 0)
        return false;
    int ax = 0, az = 0, bx = 0, bz = 0;
    st.data->WorldToAoiCell(x0, z0, &ax, &az);
    st.data->WorldToAoiCell(x1, z1, &bx, &bz);
    const int dx = ax > bx ? ax - bx : bx - ax;
    const int dz = az > bz ? az - bz : bz - az;
    return dx <= radius && dz <= radius;
}

void MapRuntime::SyncVisibleSubject(InstanceState *st, MapEntity &subject, int64_t now_ms,
                                    uint64_t map_id, AoiPushBatch *batch) {
    if (!st || subject.player_id == 0)
        return;
    const int enter_r = ResolvedRadius(*st);
    int leave_r = enter_r;
    if (AoiV2Hysteresis())
        leave_r = enter_r + AoiV2LeaveExtraCells();
    const int cap = AoiMembershipUnified() ? AoiUnifiedCap()
                                           : (st->max_visible > 0 ? st->max_visible : max_visible_);
    const int slack = AoiV2CapSlack();
    std::unordered_set<uint64_t> viewers;
    for (uint64_t id :
         NeighborhoodIdsRadius(*st, subject.PresentedX(), subject.PresentedZ(), leave_r)) {
        if (id != subject.player_id)
            viewers.insert(id);
    }
    for (const auto &vk : st->notified) {
        if (vk.second.count(subject.player_id) != 0)
            viewers.insert(vk.first);
    }
    auto stamp = [&](uint64_t version) {
        if (batch && !batch->events.empty())
            batch->events.back().notify_version = version;
    };
    for (uint64_t viewer_id : viewers) {
        auto vit = st->entities.find(viewer_id);
        if (vit == st->entities.end() || !vit->second.connected)
            continue;
        const MapEntity &viewer = vit->second;
        auto &book = st->notified[viewer_id];
        std::vector<AoiCand> cands;
        std::unordered_set<uint64_t> seen;
        for (uint64_t id :
             NeighborhoodIdsRadius(*st, viewer.PresentedX(), viewer.PresentedZ(), leave_r)) {
            if (id == viewer_id)
                continue;
            auto eit = st->entities.find(id);
            if (eit == st->entities.end() || !eit->second.connected)
                continue;
            const float dx = eit->second.PresentedX() - viewer.PresentedX();
            const float dz = eit->second.PresentedZ() - viewer.PresentedZ();
            AoiCand c;
            c.id = id;
            c.d2 = dx * dx + dz * dz;
            c.in_leave = true;
            c.in_enter = InCellRadius(*st, viewer.PresentedX(), viewer.PresentedZ(),
                                      eit->second.PresentedX(), eit->second.PresentedZ(), enter_r);
            auto nit = book.find(id);
            c.in_notified =
                nit != book.end() && nit->second.pending != InstanceState::AoiPending::Leave;
            cands.push_back(c);
            seen.insert(id);
        }
        for (const auto &nk : book) {
            if (seen.count(nk.first) != 0)
                continue;
            AoiCand c;
            c.id = nk.first;
            c.d2 = 1e12f;
            c.in_notified = nk.second.pending != InstanceState::AoiPending::Leave;
            cands.push_back(c);
        }
        const std::vector<uint64_t> desired = SelectVisible(cands, cap, slack);
        std::unordered_set<uint64_t> want(desired.begin(), desired.end());
        std::unordered_map<uint64_t, bool> in_leave_of;
        in_leave_of.reserve(cands.size());
        for (const auto &c : cands)
            in_leave_of[c.id] = c.in_leave;
        auto in_window = [&](uint64_t id) {
            auto it = in_leave_of.find(id);
            return it != in_leave_of.end() && it->second;
        };
        auto unlink_id = [&](uint64_t id) {
            auto w = st->watchers.find(id);
            if (w != st->watchers.end()) {
                w->second.erase(viewer_id);
                if (w->second.empty())
                    st->watchers.erase(w);
            }
            auto vis = st->visible_targets.find(viewer_id);
            if (vis != st->visible_targets.end()) {
                vis->second.erase(id);
                if (vis->second.empty())
                    st->visible_targets.erase(vis);
            }
        };
        auto link_id = [&](uint64_t id) {
            st->watchers[id].insert(viewer_id);
            st->visible_targets[viewer_id].insert(id);
        };
        auto entity_of = [&](uint64_t id) {
            auto eit = st->entities.find(id);
            if (eit != st->entities.end())
                return eit->second;
            MapEntity stub;
            stub.player_id = id;
            return stub;
        };
        std::vector<uint64_t> booked;
        booked.reserve(book.size());
        for (const auto &nk : book)
            booked.push_back(nk.first);
        for (uint64_t id : booked) {
            auto it = book.find(id);
            if (it == book.end() || want.count(id) != 0)
                continue;
            if (it->second.pending == InstanceState::AoiPending::Leave) {
                if (now_ms - it->second.since_ms >= 200) {
                    EmitTo(st, batch, map_id, viewer, 3, entity_of(id));
                    ServerStats::aoi_sub_leave.fetch_add(1, std::memory_order_relaxed);
                    CountAoiLeave(AoiLeaveReason::RetryResend, false);
                    stamp(it->second.version);
                    it->second.since_ms = now_ms;
                }
                continue;
            }
            if (in_window(id))
                ServerStats::aoi_cap_evict.fetch_add(1, std::memory_order_relaxed);
            {
                bool inside = false;
                auto eit = st->entities.find(id);
                if (eit != st->entities.end() && eit->second.connected)
                    inside = InCellRadius(*st, viewer.PresentedX(), viewer.PresentedZ(),
                                          eit->second.PresentedX(), eit->second.PresentedZ(),
                                          ResolvedRadius(*st));
                const auto why =
                    in_window(id) ? AoiLeaveReason::CapEvict : AoiLeaveReason::OutOfWindow;
                CountAoiLeave(why, inside);
                if (eit != st->entities.end())
                    AoiNoteLeaveCells(static_cast<int>(why),
                                      LeaveCells(st->data.get(), viewer.PresentedX(),
                                                 viewer.PresentedZ(), eit->second.PresentedX(),
                                                 eit->second.PresentedZ()));
            }
            unlink_id(id);
            it->second.pending = InstanceState::AoiPending::Leave;
            it->second.version += 1;
            it->second.since_ms = now_ms;
            EmitTo(st, batch, map_id, viewer, 3, entity_of(id));
            ServerStats::aoi_sub_leave.fetch_add(1, std::memory_order_relaxed);
            stamp(it->second.version);
            auto entered = st->enter_again.find(id);
            if (entered != st->enter_again.end()) {
                entered->second.erase(viewer_id);
                if (entered->second.empty())
                    st->enter_again.erase(entered);
            }
        }
        for (uint64_t id : desired) {
            auto it = book.find(id);
            const bool has = it != book.end();
            const bool stable = has && it->second.pending != InstanceState::AoiPending::Leave;
            if (!stable) {
                link_id(id);
                auto &item = book[id];
                item.pending = InstanceState::AoiPending::Enter;
                item.version += 1;
                item.since_ms = now_ms;
                auto left = st->last_left_ms[viewer_id].find(id);
                if (left != st->last_left_ms[viewer_id].end() && now_ms - left->second < 10000 &&
                    now_ms >= left->second)
                    ServerStats::aoi_edge_flap.fetch_add(1, std::memory_order_relaxed);
                EmitTo(st, batch, map_id, viewer, 1, entity_of(id));
                ServerStats::aoi_sub_enter.fetch_add(1, std::memory_order_relaxed);
                stamp(item.version);
                StampEnter(st, batch, entity_of(id));
            } else if (id == subject.player_id) {
                link_id(id);
                if (AllowMoveAoi(st, viewer, subject, now_ms))
                    EmitTo(st, batch, map_id, viewer, 2, subject);
            } else {
                link_id(id);
            }
        }
    }
}

std::unordered_set<uint64_t> MapRuntime::DesiredVisible(const InstanceState &st,
                                                        const MapEntity &viewer) const {
    const int enter_r = ResolvedRadius(st);
    const int leave_r = enter_r + std::max(0, AoiV2LeaveExtraCells());
    const int cap = AoiUnifiedCap();
    int slack = AoiV2CapSlack();
    if (slack >= cap)
        slack = cap - 1;
    std::vector<AoiCand> cands;
    auto vis = st.visible_targets.find(viewer.player_id);
    for (uint64_t id :
         NeighborhoodIdsRadius(st, viewer.PresentedX(), viewer.PresentedZ(), leave_r)) {
        if (id == viewer.player_id)
            continue;
        auto eit = st.entities.find(id);
        if (eit == st.entities.end() || !eit->second.connected)
            continue;
        AoiCand c;
        c.id = id;
        const float dx = eit->second.PresentedX() - viewer.PresentedX();
        const float dz = eit->second.PresentedZ() - viewer.PresentedZ();
        c.d2 = dx * dx + dz * dz;
        c.in_leave = true;
        c.in_enter = InCellRadius(st, viewer.PresentedX(), viewer.PresentedZ(),
                                  eit->second.PresentedX(), eit->second.PresentedZ(), enter_r);
        c.in_notified = vis != st.visible_targets.end() && vis->second.count(id) != 0;
        cands.push_back(c);
    }
    const auto ids = SelectVisible(cands, cap, slack);
    return std::unordered_set<uint64_t>(ids.begin(), ids.end());
}

void MapRuntime::SyncSubjectUnified(InstanceState *st, MapEntity &subject, int64_t now_ms,
                                    uint64_t map_id, AoiPushBatch *batch) {
    if (!st)
        return;
    const int enter_r = ResolvedRadius(*st);
    const int leave_r = enter_r + std::max(0, AoiV2LeaveExtraCells());
    std::unordered_set<uint64_t> viewers;
    for (uint64_t id :
         NeighborhoodIdsRadius(*st, subject.PresentedX(), subject.PresentedZ(), leave_r)) {
        if (id != subject.player_id)
            viewers.insert(id);
    }
    auto wit = st->watchers.find(subject.player_id);
    if (wit != st->watchers.end())
        viewers.insert(wit->second.begin(), wit->second.end());
    for (uint64_t vid : viewers) {
        auto rit = st->entities.find(vid);
        if (rit == st->entities.end() || !rit->second.connected)
            continue;
        const auto desired = DesiredVisible(*st, rit->second);
        const bool want = desired.count(subject.player_id) != 0;
        auto vis = st->visible_targets.find(vid);
        const bool known =
            vis != st->visible_targets.end() && vis->second.count(subject.player_id) != 0;
        const bool in_enter = InCellRadius(*st, rit->second.PresentedX(), rit->second.PresentedZ(),
                                           subject.PresentedX(), subject.PresentedZ(), enter_r);
        // 外圈不把没看过的人记成已可见，否则走进进入范围时不会再发 ENTER。
        if (want && (known || in_enter)) {
            st->watchers[subject.player_id].insert(vid);
            st->visible_targets[vid].insert(subject.player_id);
            if (!known) {
                EmitTo(st, batch, map_id, rit->second, 1, subject);
                StampEnter(st, batch, subject);
                ServerStats::aoi_sub_enter.fetch_add(1, std::memory_order_relaxed);
            } else if (AllowMoveAoi(st, rit->second, subject, now_ms)) {
                EmitTo(st, batch, map_id, rit->second, 2, subject);
                ServerStats::aoi_move_events.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
        }
        if (!known)
            continue;
        const bool inside = InCellRadius(*st, rit->second.PresentedX(), rit->second.PresentedZ(),
                                         subject.PresentedX(), subject.PresentedZ(), enter_r);
        EmitTo(st, batch, map_id, rit->second, 2, subject);
        EmitTo(st, batch, map_id, rit->second, 3, subject);
        ServerStats::aoi_sub_leave.fetch_add(1, std::memory_order_relaxed);
        CountAoiLeave(inside ? AoiLeaveReason::CapEvict : AoiLeaveReason::OutOfWindow, inside);
        RememberLeave(st, batch, subject, now_ms);
        st->visible_targets[vid].erase(subject.player_id);
        if (st->visible_targets[vid].empty())
            st->visible_targets.erase(vid);
        auto live = st->watchers.find(subject.player_id);
        if (live != st->watchers.end()) {
            live->second.erase(vid);
            if (live->second.empty())
                st->watchers.erase(live);
        }
    }
}

void MapRuntime::ForgetViewer(InstanceState *st, uint64_t viewer_id) {
    if (!st)
        return;
    auto it = st->visible_targets.find(viewer_id);
    if (it != st->visible_targets.end()) {
        for (uint64_t tid : it->second) {
            auto w = st->watchers.find(tid);
            if (w == st->watchers.end())
                continue;
            w->second.erase(viewer_id);
            if (w->second.empty())
                st->watchers.erase(w);
        }
        st->visible_targets.erase(it);
    }
    st->move_notify_ms.erase(viewer_id);
    for (auto &kv : st->move_notify_ms)
        kv.second.erase(viewer_id);
    st->notified.erase(viewer_id);
    st->last_left_ms.erase(viewer_id);
}

void MapRuntime::RefreshViewers(InstanceState *st, const std::vector<uint64_t> &viewer_ids,
                                uint64_t mover_id, uint64_t silent_viewer, uint64_t map_instance_id,
                                AoiPushBatch *pushes) {
    if (!st)
        return;
    const auto t0 = std::chrono::steady_clock::now();
    std::unordered_set<uint64_t> uniq(viewer_ids.begin(), viewer_ids.end());
    for (uint64_t viewer_id : uniq) {
        auto eit = st->entities.find(viewer_id);
        if (eit == st->entities.end() || !eit->second.connected)
            continue;
        const MapEntity &viewer = eit->second;
        std::unordered_set<uint64_t> old;
        auto oit = st->visible_targets.find(viewer_id);
        if (oit != st->visible_targets.end())
            old = oit->second;
        auto neu = AoiMembershipUnified() ? DesiredVisible(*st, viewer) : VisibleIds(*st, viewer);
        const bool emit = viewer_id != silent_viewer;
        const int radius = ResolvedRadius(*st);
        for (uint64_t tid : old) {
            if (neu.count(tid))
                continue;
            auto tit = st->entities.find(tid);
            // 还在格子视野里、只是人数封顶没选中时，不要先 LEAVE。走出格子视野必须 LEAVE。
            if (tit != st->entities.end() && tit->second.connected && st->data && radius >= 0) {
                int vx = 0, vz = 0, tx = 0, tz = 0;
                st->data->WorldToAoiCell(viewer.PresentedX(), viewer.PresentedZ(), &vx, &vz);
                st->data->WorldToAoiCell(tit->second.PresentedX(), tit->second.PresentedZ(), &tx,
                                         &tz);
                const int cdx = vx > tx ? vx - tx : tx - vx;
                const int cdz = vz > tz ? vz - tz : tz - vz;
                int keep_radius = radius + std::max(0, AoiV2LeaveExtraCells());
                if (cdx <= keep_radius && cdz <= keep_radius && !AoiV2VisibleSet() &&
                    !AoiMembershipUnified()) {
                    neu.insert(tid);
                    continue;
                }
            }
            auto w = st->watchers.find(tid);
            if (w != st->watchers.end()) {
                w->second.erase(viewer_id);
                if (w->second.empty())
                    st->watchers.erase(w);
            }
            if (!emit)
                continue;
            MapEntity snap;
            if (tit != st->entities.end())
                snap = tit->second;
            else
                snap.player_id = tid;
            EmitTo(st, pushes, map_instance_id, viewer, 2, snap);
            EmitTo(st, pushes, map_instance_id, viewer, 3, snap);
            ServerStats::aoi_sub_leave.fetch_add(1, std::memory_order_relaxed);
            {
                const bool inside =
                    tit != st->entities.end() && tit->second.connected &&
                    InCellRadius(*st, viewer.PresentedX(), viewer.PresentedZ(),
                                 tit->second.PresentedX(), tit->second.PresentedZ(), radius);
                CountAoiLeave(inside ? AoiLeaveReason::CapEvict : AoiLeaveReason::OutOfWindow,
                              inside);
            }
            RememberLeave(st, pushes, snap, NowMs());
        }
        for (uint64_t tid : neu) {
            if (old.count(tid))
                continue;
            st->watchers[tid].insert(viewer_id);
            if (!emit)
                continue;
            auto tit = st->entities.find(tid);
            if (tit != st->entities.end()) {
                EmitTo(st, pushes, map_instance_id, viewer, 1, tit->second);
                StampEnter(st, pushes, tit->second);
                ServerStats::aoi_sub_enter.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (neu.empty())
            st->visible_targets.erase(viewer_id);
        else
            st->visible_targets[viewer_id] = neu;
        if (mover_id != 0 && mover_id != viewer_id && old.count(mover_id) && neu.count(mover_id)) {
            auto mit = st->entities.find(mover_id);
            // 必须用墙钟 NowMs。last_move_server_ms 可能早于最近一次 AdvancePresented，
            // 拿旧 now 去比已经推进的 aoi → 假 drifted，还会把 last_present 回拨（C1g）。
            if (mit != st->entities.end() && AllowMoveAoi(st, viewer, mit->second, NowMs())) {
                EmitTo(st, pushes, map_instance_id, viewer, 2, mit->second);
                ServerStats::aoi_move_events.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    const auto us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    ServerStats::aoi_refresh_us_sum.fetch_add(static_cast<uint64_t>(us < 0 ? 0 : us),
                                              std::memory_order_relaxed);
    ServerStats::aoi_refresh_count.fetch_add(1, std::memory_order_relaxed);
    ServerStats::aoi_refresh_viewers_sum.fetch_add(uniq.size(), std::memory_order_relaxed);
}

void MapRuntime::FillSnapshot(const InstanceState &st, uint64_t viewer_id,
                              std::vector<MapEntity> *aoi_snapshot) const {
    if (!aoi_snapshot)
        return;
    aoi_snapshot->clear();
    auto vit = st.visible_targets.find(viewer_id);
    if (vit == st.visible_targets.end())
        return;
    for (uint64_t tid : vit->second) {
        auto it = st.entities.find(tid);
        if (it != st.entities.end() && it->second.connected)
            aoi_snapshot->push_back(it->second);
    }
}

void MapRuntime::RemovePlayerInterest(InstanceState *st, uint64_t map_instance_id,
                                      uint64_t player_id, AoiPushBatch *pushes, bool erase_entity) {
    if (!st)
        return;
    auto eit = st->entities.find(player_id);
    if (eit == st->entities.end())
        return;
    const MapEntity gone = eit->second;
    std::vector<uint64_t> viewers = NeighborhoodIds(*st, gone.x, gone.z);
    auto wit = st->watchers.find(player_id);
    if (wit != st->watchers.end())
        viewers.insert(viewers.end(), wit->second.begin(), wit->second.end());
    std::unordered_set<uint64_t> uniq(viewers.begin(), viewers.end());
    for (uint64_t vid : uniq) {
        if (vid == player_id)
            continue;
        auto vit = st->visible_targets.find(vid);
        if (vit == st->visible_targets.end() || vit->second.count(player_id) == 0)
            continue;
        vit->second.erase(player_id);
        if (vit->second.empty())
            st->visible_targets.erase(vit);
        auto rit = st->entities.find(vid);
        if (rit != st->entities.end() && rit->second.connected) {
            EmitTo(st, pushes, map_instance_id, rit->second, 3, gone);
            CountAoiLeave(
                erase_entity ? AoiLeaveReason::RemoveInterest : AoiLeaveReason::Disconnect, false);
            RememberLeave(st, pushes, gone, NowMs());
        }
    }
    ForgetViewer(st, player_id);
    st->watchers.erase(player_id);
    st->enter_again.erase(player_id);
    for (auto it = st->enter_again.begin(); it != st->enter_again.end();) {
        it->second.erase(player_id);
        if (it->second.empty())
            it = st->enter_again.erase(it);
        else
            ++it;
    }
    std::vector<uint64_t> leave_subjects;
    for (const auto &kv : st->leave_again) {
        if (kv.second.count(player_id) != 0)
            leave_subjects.push_back(kv.first);
    }
    for (uint64_t subject : leave_subjects)
        DropPendingLeave(st, player_id, subject, AoiLeaveDropReason::ViewerOffline);
    st->leave_backoff.erase(player_id);
    AoiDropViewerLeavePending(player_id);
    for (auto it = st->notified.begin(); it != st->notified.end();) {
        if (it->first == player_id) {
            it = st->notified.erase(it);
            continue;
        }
        auto sub = it->second.find(player_id);
        if (sub != it->second.end()) {
            auto rit = st->entities.find(it->first);
            if (rit != st->entities.end() && rit->second.connected) {
                EmitTo(st, pushes, map_instance_id, rit->second, 3, gone);
                CountAoiLeave(erase_entity ? AoiLeaveReason::RemoveInterest
                                           : AoiLeaveReason::Disconnect,
                              false);
                RememberLeave(st, pushes, gone, NowMs());
            }
            it->second.erase(sub);
        }
        if (it->second.empty())
            it = st->notified.erase(it);
        else
            ++it;
    }
    st->last_left_ms.erase(player_id);
    for (auto &kv : st->last_left_ms)
        kv.second.erase(player_id);
    RemoveFromCell(st, gone);
    if (erase_entity) {
        st->entities.erase(player_id);
        st->entity_count.fetch_sub(1, std::memory_order_relaxed);
    } else {
        auto left = st->entities.find(player_id);
        if (left != st->entities.end()) {
            left->second.connected = false;
            left->second.disconnected_ms = NowMs();
        }
    }
    if (!AoiV2VisibleSet())
        RefreshViewers(st, viewers, 0, 0, map_instance_id, pushes);
}

void MapRuntime::EmitTo(InstanceState *st, AoiPushBatch *pushes, uint64_t map_id,
                        const MapEntity &recipient, int op, const MapEntity &snapshot) {
    if (!pushes || !recipient.connected || recipient.player_id == 0)
        return;
    pushes->map_instance_id = map_id;
    AoiRecipientEvent ev;
    ev.recipient_id = recipient.player_id;
    ev.gateway_instance_id = recipient.gateway_instance_id;
    ev.session_id = recipient.session_id;
    ev.op = op;
    ev.snapshot = snapshot;
    if (ev.snapshot.aoi_live) {
        ev.snapshot.x = ev.snapshot.aoi_x;
        ev.snapshot.z = ev.snapshot.aoi_z;
    }
    // 这一跳的采样时间。不复用移动被接受的时刻，也不能早于该实体上一条 AOI 事件。
    int64_t sample = NowMs();
    if (st && ev.snapshot.player_id != 0) {
        int64_t &last = st->last_aoi_event_ms[ev.snapshot.player_id];
        if (sample <= last)
            sample = last + 1;
        last = sample;
    }
    ev.snapshot.last_move_server_ms = sample;
    if (AoiTraceEnabled()) {
        AoiTraceFields tr;
        tr.viewer = ev.recipient_id;
        tr.subject = ev.snapshot.player_id;
        tr.op = ev.op;
        tr.version = ev.notify_version != 0 ? ev.notify_version : ev.snapshot.state_seq;
        tr.offer_ms = sample;
        AoiTrace(tr);
    }
    pushes->events.push_back(std::move(ev));
}

bool MapRuntime::HasPlayer(uint64_t map_instance_id, uint64_t player_id) const {
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto mit = maps_.find(map_instance_id);
        if (mit == maps_.end() || !mit->second)
            return false;
        st = mit->second;
    }
    auto inst = LockInst(st);
    if (st->unloaded)
        return false;
    return st->entities.count(player_id) != 0;
}

void MapRuntime::CollectXz(uint64_t map_instance_id, uint64_t except_player,
                           std::vector<std::pair<float, float>> *out) const {
    if (out)
        out->clear();
    if (!out || map_instance_id == 0)
        return;
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto mit = maps_.find(map_instance_id);
        if (mit == maps_.end() || !mit->second)
            return;
        st = mit->second;
    }
    auto inst = LockInst(st);
    if (st->unloaded)
        return;
    out->reserve(st->entities.size());
    for (const auto &kv : st->entities) {
        if (kv.first == except_player)
            continue;
        out->emplace_back(kv.second.x, kv.second.z);
    }
}

uint32_t MapRuntime::ConnectedCount(uint64_t map_instance_id) const {
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto mit = maps_.find(map_instance_id);
        if (mit == maps_.end() || !mit->second)
            return 0;
        st = mit->second;
    }
    auto inst = LockInst(st);
    if (st->unloaded)
        return 0;
    uint32_t n = 0;
    for (const auto &kv : st->entities) {
        if (kv.second.connected)
            ++n;
    }
    return n;
}

uint64_t MapRuntime::PlayerMap(uint64_t player_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = player_map_.find(player_id);
    return it == player_map_.end() ? 0 : it->second;
}

bool MapRuntime::CollectFullView(uint64_t player_id, FullView *out) const {
    if (out)
        *out = FullView{};
    if (!out || player_id == 0)
        return false;
    out->radius_m = 32.f;
    uint64_t mid = 0;
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto pit = player_map_.find(player_id);
        if (pit == player_map_.end()) {
            out->step = "not_on_map";
            return true;
        }
        mid = pit->second;
        auto mit = maps_.find(mid);
        if (mit == maps_.end() || !mit->second) {
            out->step = "not_on_map";
            return true;
        }
        st = mit->second;
    }
    auto inst = LockInst(st);
    out->map_instance_id = mid;
    if (st->unloaded || !st->data) {
        out->step = "no_map_data";
        return true;
    }
    auto eit = st->entities.find(player_id);
    if (eit == st->entities.end()) {
        out->step = "not_on_map";
        return true;
    }
    out->self = eit->second;
    out->cell_m = st->data->aoi_cell_size();
    out->radius_cells = ResolvedRadius(*st);
    auto cit = st->visible_targets.find(player_id);
    out->cache_n = cit == st->visible_targets.end() ? 0 : cit->second.size();
    // 断线后实体还在，但已经从格子里摘掉，推送兴趣也不再维护。
    // 这时缓存一定是空的；回 ok 加空列表会让客户端把还在画面里的人删掉。
    if (!eit->second.connected) {
        out->step = "viewer_not_online";
        return true;
    }
    const auto ids = VisibleIds(*st, eit->second);
    struct Near {
        uint64_t id = 0;
        float d2 = 0.f;
        MapEntity entity;
    };
    std::vector<Near> picked;
    picked.reserve(ids.size() + 8);
    auto consider = [&](const MapEntity &other) {
        if (other.player_id == player_id || other.player_id == 0 || !other.connected)
            return;
        const float dx = other.PresentedX() - eit->second.PresentedX();
        const float dz = other.PresentedZ() - eit->second.PresentedZ();
        const float d2 = dx * dx + dz * dz;
        const bool in_push = ids.count(other.player_id) != 0;
        const bool within_32 = d2 <= out->radius_m * out->radius_m;
        if (!in_push && !within_32)
            return;
        for (const auto &n : picked) {
            if (n.id == other.player_id)
                return;
        }
        MapEntity shown = other;
        if (shown.aoi_live) {
            shown.x = shown.aoi_x;
            shown.z = shown.aoi_z;
        }
        picked.push_back(Near{other.player_id, d2, shown});
    };
    for (uint64_t tid : ids) {
        auto tit = st->entities.find(tid);
        if (tit != st->entities.end())
            consider(tit->second);
    }
    for (const auto &kv : st->entities)
        consider(kv.second);
    const size_t cap = static_cast<size_t>(st->max_visible > 0 ? st->max_visible : max_visible_);
    if (picked.size() > cap) {
        std::nth_element(picked.begin(), picked.begin() + static_cast<std::ptrdiff_t>(cap),
                         picked.end(), [](const Near &a, const Near &b) {
                             if (a.d2 < b.d2)
                                 return true;
                             if (b.d2 < a.d2)
                                 return false;
                             return a.id < b.id;
                         });
        picked.resize(cap);
    }
    out->interest.reserve(picked.size());
    for (const auto &n : picked)
        out->interest.push_back(n.entity);
    // 格子里还有在线的人，但兴趣集是空的：不能回 ok 加空列表。客户端会按全量替换，
    // 把画面上的人删掉。让它重试，而不是把「周围有人」写成空视野。
    if (out->interest.empty()) {
        // 第一遍漏掉的在线邻居也要补上。周围有人时不能回空表，快照会把人拉回出生点或删掉。
        for (const auto &kv : st->entities) {
            if (kv.first == player_id || !kv.second.connected)
                continue;
            const float dx = kv.second.PresentedX() - eit->second.PresentedX();
            const float dz = kv.second.PresentedZ() - eit->second.PresentedZ();
            if (dx * dx + dz * dz > out->radius_m * out->radius_m)
                continue;
            MapEntity shown = kv.second;
            if (shown.aoi_live) {
                shown.x = shown.aoi_x;
                shown.z = shown.aoi_z;
            }
            out->interest.push_back(shown);
        }
    }
    if (out->interest.empty()) {
        const auto neigh = NeighborhoodIds(*st, eit->second.PresentedX(), eit->second.PresentedZ());
        for (uint64_t id : neigh) {
            if (id == player_id)
                continue;
            auto nit = st->entities.find(id);
            if (nit != st->entities.end() && nit->second.connected) {
                out->ready = false;
                out->step = "view_inconsistent";
                return true;
            }
        }
    }
    out->ready = true;
    out->step = out->interest.empty() ? "view_empty" : "interest_live";
    return true;
}

bool MapRuntime::SnapshotView(uint64_t player_id, MapEntity *self_out,
                              std::vector<MapEntity> *aoi_snapshot,
                              uint64_t *map_instance_id) const {
    uint64_t mid = 0;
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto pit = player_map_.find(player_id);
        if (pit == player_map_.end())
            return false;
        mid = pit->second;
        auto mit = maps_.find(mid);
        if (mit == maps_.end() || !mit->second)
            return false;
        st = mit->second;
    }
    auto inst = LockInst(st);
    if (st->unloaded)
        return false;
    auto eit = st->entities.find(player_id);
    if (eit == st->entities.end())
        return false;
    if (map_instance_id)
        *map_instance_id = mid;
    if (self_out)
        *self_out = eit->second;
    if (!eit->second.connected) {
        if (aoi_snapshot)
            aoi_snapshot->clear();
        return true;
    }
    FillSnapshot(*st, player_id, aoi_snapshot);
    return true;
}

void MapRuntime::CopyVisibleSets(
    std::vector<std::pair<uint64_t, std::vector<uint64_t>>> *out) const {
    if (!out)
        return;
    out->clear();
    std::vector<std::shared_ptr<InstanceState>> maps;
    {
        std::lock_guard<std::mutex> reg(mu_);
        maps.reserve(maps_.size());
        for (const auto &kv : maps_) {
            if (kv.second)
                maps.push_back(kv.second);
        }
    }
    for (const auto &st : maps) {
        auto inst = LockInst(st);
        if (!st || st->unloaded)
            continue;
        for (const auto &kv : st->visible_targets) {
            std::vector<uint64_t> ids(kv.second.begin(), kv.second.end());
            std::sort(ids.begin(), ids.end());
            out->emplace_back(kv.first, std::move(ids));
        }
    }
}

int MapRuntime::TotalEntityCount() const {
    std::lock_guard<std::mutex> lk(mu_);
    int n = 0;
    for (const auto &kv : maps_) {
        if (kv.second)
            n += kv.second->entity_count.load(std::memory_order_relaxed);
    }
    return n;
}

bool MapRuntime::ViewerConnected(uint64_t player_id) const {
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto pit = player_map_.find(player_id);
        if (pit == player_map_.end())
            return false;
        auto mit = maps_.find(pit->second);
        if (mit == maps_.end() || !mit->second)
            return false;
        st = mit->second;
    }
    auto inst = LockInst(st);
    auto eit = st->entities.find(player_id);
    return eit != st->entities.end() && eit->second.connected;
}

std::vector<uint64_t> MapRuntime::ListPlayers() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<uint64_t> out;
    out.reserve(player_map_.size());
    for (const auto &kv : player_map_)
        out.push_back(kv.first);
    return out;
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
