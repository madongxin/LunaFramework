/**
 * @file MapRuntimePresent.cpp
 * @brief MapRuntime::AdvancePresented — AOI 呈现推进与外推相关步进（原样搬迁）
 */

#include "MapRuntime.h"
#include "MapPresent.h"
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

void MapRuntime::AdvancePresented(std::vector<AoiPushBatch> *batches) {
    if (!batches)
        return;
    int64_t pending_n = 0;
    std::vector<int64_t> leave_ages;
    std::vector<int64_t> visible_counts;
    bool scanned = false;
    std::vector<std::pair<uint64_t, std::shared_ptr<InstanceState>>> maps;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto &kv : maps_) {
            if (kv.second)
                maps.emplace_back(kv.first, kv.second);
        }
    }
    // 呈现步进必须与外推 pred 同一套墙钟与速度模型：
    // C1b/C1e：按 last_present_ms 的墙钟 Δt，禁止固定 0.2s / 0.25s 硬顶。
    // C1f：也不再对单步 Δt 做 2s 封顶——少走会与无封顶的 pred 再次假 drifted。
    // 只钳到权威点。
    for (const auto &item : maps) {
        AdvancePresentedMap(item, batches, &pending_n, &leave_ages, &visible_counts, &scanned);
    }

    if (scanned)
        PublishPresentScanStats(pending_n, std::move(leave_ages), std::move(visible_counts));
    std::vector<std::pair<uint64_t, uint64_t>> queued_leaves;
    std::vector<std::shared_ptr<InstanceState>> held;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto &kv : maps_) {
            if (kv.second)
                held.push_back(kv.second);
        }
    }
    for (const auto &st : held) {
        auto lock = LockInst(st);
        if (!st || st->unloaded)
            continue;
        for (const auto &sk : st->leave_again) {
            for (const auto &vk : sk.second)
                queued_leaves.emplace_back(vk.first, sk.first);
        }
    }
    AoiMeasureLeaveInconsistent(queued_leaves);
}
void MapRuntime::AdvancePresentedMap(
    const std::pair<uint64_t, std::shared_ptr<InstanceState>> &item,
    std::vector<AoiPushBatch> *batches, int64_t *pending_n, std::vector<int64_t> *leave_ages,
    std::vector<int64_t> *visible_counts, bool *scanned) {

    AoiPushBatch batch;
    batch.map_instance_id = item.first;
    InstanceState *st = item.second.get();
    {
        auto lock = LockInst(item.second);
        if (!st->data)
            return;
    }
    // 一次持锁最多 N 个人或 2ms。放锁后 Move 才能把自己的回包写出去。
    // 复杂度：每一片 O(片内人数 × 该人的观察者数)，不是一整张图。
    // 在 AOI 内的人同步当前坐标。离开 AOI 的人发 LEAVE，客户端不能留着旧坐标的模型。
    auto sync_pose = [&](MapEntity &subject, int64_t now_ms) {
        SyncPresentedPose(st, subject, now_ms, item.first, &batch);
    };
    std::vector<uint64_t> order;
    {
        auto snap = LockInst(item.second);
        order.reserve(st->entities.size());
        for (const auto &kv : st->entities)
            order.push_back(kv.first);
    }
    const int slice_n = AoiPresentSliceEntities();
    const int slice_us = AoiPresentSliceUs();
    size_t cursor = 0;
    while (cursor < order.size()) {
        {
            auto lock = LockInst(item.second);
            const auto slice_t0 = std::chrono::steady_clock::now();
            int processed = 0;
            for (; cursor < order.size(); ++cursor) {
                if (processed > 0) {
                    const auto used = std::chrono::duration_cast<std::chrono::microseconds>(
                                          std::chrono::steady_clock::now() - slice_t0)
                                          .count();
                    if (processed >= slice_n || used >= slice_us)
                        break;
                }
                ++processed;
                auto found = st->entities.find(order[cursor]);
                if (found == st->entities.end())
                    continue;
                MapEntity &e = found->second;
                if (!e.connected || !e.aoi_live)
                    continue;
                const float dx = e.x - e.aoi_x;
                const float dz = e.z - e.aoi_z;
                const float dist = std::sqrt(dx * dx + dz * dz);
                const int64_t now_present = NowMs();
                if (dist < 0.4f) {
                    if (std::fabs(e.vx) > 0.05f || std::fabs(e.vz) > 0.05f) {
                        e.vx = 0.f;
                        e.vz = 0.f;
                        e.move_start_ms = now_present;
                        e.aoi_x = e.x;
                        e.aoi_z = e.z;
                        e.last_present_ms = now_present;
                        int arrived_watchers = 0;
                        auto arrived_wit = st->watchers.find(e.player_id);
                        if (arrived_wit != st->watchers.end())
                            arrived_watchers = static_cast<int>(arrived_wit->second.size());
                        LogMoveTrace("arrive", e, e.x, e.z, 0.f, 0.f, arrived_watchers, false,
                                     false, false);
                        sync_pose(e, now_present);
                    }
                    continue;
                }
                // 尚未对齐过呈现时钟：先打戳，本拍不迈大步，避免与刚 emit 的 rec 错位。
                if (e.last_present_ms <= 0) {
                    e.last_present_ms = now_present;
                    continue;
                }
                float dt_sec = static_cast<float>(now_present - e.last_present_ms) / 1000.f;
                if (dt_sec < 0.001f)
                    dt_sec = 0.001f;
                e.last_present_ms = now_present;
                const float speed = std::sqrt(e.vx * e.vx + e.vz * e.vz);
                float nx = e.aoi_x;
                float nz = e.aoi_z;
                if (speed > 0.05f) {
                    // 与客户端外推同一模型：pos += vel * dt，再钳到不超过权威点。
                    nx = e.aoi_x + e.vx * dt_sec;
                    nz = e.aoi_z + e.vz * dt_sec;
                    const float mx = nx - e.aoi_x;
                    const float mz = nz - e.aoi_z;
                    if (mx * dx + mz * dz >= dist * dist) {
                        nx = e.x;
                        nz = e.z;
                    }
                } else {
                    const float step = std::min(dist, 10.f * dt_sec);
                    nx = e.aoi_x + dx / dist * step;
                    nz = e.aoi_z + dz / dist * step;
                }
                int ocx = 0, ocz = 0, ncx = 0, ncz = 0;
                st->data->WorldToAoiCell(e.aoi_x, e.aoi_z, &ocx, &ocz);
                st->data->WorldToAoiCell(nx, nz, &ncx, &ncz);
                RemoveFromCell(st, e);
                e.aoi_x = nx;
                e.aoi_z = nz;
                PlaceInCell(st, e);
                const bool same_cell = ocx == ncx && ocz == ncz;
                // 格子没变时成员关系不变。重扫整片视野会占住这张图的锁，后面的 Move 回包就排到几秒。
                if (same_cell && !AoiV2VisibleSet()) {
                    std::vector<uint64_t> wids;
                    auto wit = st->watchers.find(e.player_id);
                    if (wit != st->watchers.end())
                        wids.assign(wit->second.begin(), wit->second.end());
                    const int64_t now_ms = NowMs();
                    for (uint64_t vid : wids) {
                        auto rit = st->entities.find(vid);
                        if (rit == st->entities.end() || !rit->second.connected)
                            continue;
                        if (!AllowMoveAoi(st, rit->second, e, now_ms))
                            continue;
                        EmitTo(st, &batch, item.first, rit->second, 2, e);
                        ServerStats::aoi_move_events.fetch_add(1, std::memory_order_relaxed);
                    }
                    continue;
                }
                sync_pose(e, NowMs());
                if (same_cell || AoiV2VisibleSet())
                    continue;
                std::vector<uint64_t> viewers = NeighborhoodIds(*st, e.aoi_x, e.aoi_z);
                auto wit = st->watchers.find(e.player_id);
                if (wit != st->watchers.end())
                    viewers.insert(viewers.end(), wit->second.begin(), wit->second.end());
                RefreshViewers(st, viewers, e.player_id, 0, item.first, &batch);
            }
            const bool last = cursor >= order.size();
            if (last) {
                const int64_t now_ms = NowMs();
                RetryPendingEnters(st, item.first, now_ms, &batch);
                RetryPendingLeaves(st, item.first, now_ms, &batch);
            }
            const auto used = std::chrono::duration_cast<std::chrono::microseconds>(
                                  std::chrono::steady_clock::now() - slice_t0)
                                  .count();
            AoiNotePresentSlice(used, processed);
            int64_t prev = ServerStats::aoi_present_slice_us_max.load(std::memory_order_relaxed);
            while (used > prev && !ServerStats::aoi_present_slice_us_max.compare_exchange_weak(
                                      prev, used, std::memory_order_relaxed)) {
            }
            if (!batch.events.empty()) {
                batches->push_back(std::move(batch));
                // move 后 events 已空，enqueued_ms 仍是 0。显式重置，避免复用已移走的对象。
                batch = AoiPushBatch{};
                batch.map_instance_id = item.first;
            }
            if (last && AoiV2VisibleSet()) {
                *scanned = true;
                const int64_t now = NowMs();
                for (const auto &book : st->notified) {
                    int64_t vis = 0;
                    for (const auto &note : book.second) {
                        if (note.second.pending == InstanceState::AoiPending::Leave) {
                            ++(*pending_n);
                            const int64_t age = now - note.second.since_ms;
                            leave_ages->push_back(age > 0 ? age : 0);
                        } else {
                            ++vis;
                        }
                    }
                    visible_counts->push_back(vis);
                }
            }
        }
        if (cursor < order.size()) {
            const int pause_us = AoiPresentSlicePauseUs();
            if (pause_us > 0)
                std::this_thread::sleep_for(std::chrono::microseconds(pause_us));
            else
                std::this_thread::yield();
        }
    }
    if (order.empty()) {
        auto lock = LockInst(item.second);
        const int64_t now_ms = NowMs();
        RetryPendingEnters(st, item.first, now_ms, &batch);
        RetryPendingLeaves(st, item.first, now_ms, &batch);
        if (!batch.events.empty())
            batches->push_back(std::move(batch));
    }
}

void MapRuntime::PublishPresentScanStats(int64_t pending_n, std::vector<int64_t> leave_ages,
                                         std::vector<int64_t> visible_counts) {
    ServerStats::aoi_leave_pending.store(pending_n, std::memory_order_relaxed);
    ServerStats::aoi_leave_age_p50_ms.store(PercentileOf(leave_ages, 0.50),
                                            std::memory_order_relaxed);
    ServerStats::aoi_leave_age_p95_ms.store(PercentileOf(leave_ages, 0.95),
                                            std::memory_order_relaxed);
    ServerStats::aoi_leave_age_p99_ms.store(PercentileOf(leave_ages, 0.99),
                                            std::memory_order_relaxed);
    ServerStats::aoi_leave_age_max_ms.store(PercentileOf(leave_ages, 1.0),
                                            std::memory_order_relaxed);
    ServerStats::aoi_visible_p50.store(PercentileOf(visible_counts, 0.50),
                                       std::memory_order_relaxed);
    ServerStats::aoi_visible_p95.store(PercentileOf(visible_counts, 0.95),
                                       std::memory_order_relaxed);
    ServerStats::aoi_visible_p99.store(PercentileOf(visible_counts, 0.99),
                                       std::memory_order_relaxed);
    ServerStats::aoi_visible_max.store(PercentileOf(visible_counts, 1.0),
                                       std::memory_order_relaxed);
    for (int64_t n : visible_counts)
        AoiNoteVisiblePerViewer(static_cast<int>(n));
}

void MapRuntime::SyncPresentedPose(InstanceState *st, MapEntity &subject, int64_t now_ms,
                                   uint64_t map_id, AoiPushBatch *batch) {

    if (AoiV2VisibleSet()) {
        SyncVisibleSubject(st, subject, now_ms, map_id, batch);
        return;
    }
    if (AoiMembershipUnified()) {
        SyncSubjectUnified(st, subject, now_ms, map_id, batch);
        return;
    }
    const int enter_r = ResolvedRadius(*st);
    const int leave_r = enter_r + std::max(0, AoiV2LeaveExtraCells());
    auto collect = [&](int radius, std::unordered_set<uint64_t> *out) {
        for (uint64_t vid :
             NeighborhoodIdsRadius(*st, subject.PresentedX(), subject.PresentedZ(), radius)) {
            if (vid == subject.player_id)
                continue;
            auto rit = st->entities.find(vid);
            if (rit == st->entities.end() || !rit->second.connected)
                continue;
            out->insert(vid);
        }
    };
    std::unordered_set<uint64_t> keep;
    std::unordered_set<uint64_t> fresh;
    collect(leave_r, &keep);
    collect(enter_r, &fresh);
    auto pend = st->leave_again.find(subject.player_id);
    if (pend != st->leave_again.end()) {
        std::vector<uint64_t> drop_pend;
        for (const auto &kv : pend->second) {
            // 只在走进进入范围时停掉离开重发。外圈还没发 ENTER，不能把离开补发也停掉。
            if (fresh.count(kv.first) != 0)
                drop_pend.push_back(kv.first);
        }
        for (uint64_t vid : drop_pend)
            DropPendingLeave(st, vid, subject.player_id, AoiLeaveDropReason::BackInWindow);
    }
    std::unordered_set<uint64_t> old;
    auto wit = st->watchers.find(subject.player_id);
    if (wit != st->watchers.end())
        old.insert(wit->second.begin(), wit->second.end());
    for (const auto &vis_kv : st->visible_targets) {
        if (vis_kv.second.count(subject.player_id) != 0)
            old.insert(vis_kv.first);
    }
    std::unordered_set<uint64_t> still;
    int left = 0;
    // 一边走出窗口时，两边的客户端都要收到 LEAVE。只告诉观察者「主体走了」，
    // 主体自己的屏幕上会留下观察者的模型。
    auto notify_leave = [&](const MapEntity &gone, const MapEntity &seer) {
        EmitTo(st, batch, map_id, seer, 2, gone);
        ServerStats::aoi_move_events.fetch_add(1, std::memory_order_relaxed);
        EmitTo(st, batch, map_id, seer, 3, gone);
        ServerStats::aoi_sub_leave.fetch_add(1, std::memory_order_relaxed);
        CountAoiLeave(AoiLeaveReason::OutOfWindow,
                      InCellRadius(*st, seer.PresentedX(), seer.PresentedZ(), gone.PresentedX(),
                                   gone.PresentedZ(), enter_r));
        AoiNoteLeaveCells(static_cast<int>(AoiLeaveReason::OutOfWindow),
                          LeaveCells(st->data.get(), seer.PresentedX(), seer.PresentedZ(),
                                     gone.PresentedX(), gone.PresentedZ()));
        RememberLeave(st, batch, gone, now_ms);
    };
    auto erase_visible = [&](uint64_t viewer, uint64_t target) {
        auto vis = st->visible_targets.find(viewer);
        if (vis == st->visible_targets.end())
            return;
        vis->second.erase(target);
        if (vis->second.empty())
            st->visible_targets.erase(vis);
    };
    auto erase_watcher = [&](uint64_t target, uint64_t viewer) {
        auto w = st->watchers.find(target);
        if (w == st->watchers.end())
            return;
        w->second.erase(viewer);
        if (w->second.empty())
            st->watchers.erase(w);
    };
    for (uint64_t vid : old) {
        if (keep.count(vid) != 0) {
            still.insert(vid);
            continue;
        }
        auto rit = st->entities.find(vid);
        if (rit == st->entities.end() || !rit->second.connected)
            continue;
        notify_leave(subject, rit->second);
        notify_leave(rit->second, subject);
        ++left;
        erase_visible(vid, subject.player_id);
        erase_visible(subject.player_id, vid);
        erase_watcher(vid, subject.player_id);
    }
    if (left > 0)
        LogMoveTrace("leave", subject, subject.PresentedX(), subject.PresentedZ(), 0.f, 0.f, left,
                     false, false, false);
    auto &live = st->watchers[subject.player_id];
    live.clear();
    for (uint64_t vid : keep)
        still.insert(vid);
    for (uint64_t vid : still) {
        auto rit = st->entities.find(vid);
        if (rit == st->entities.end() || !rit->second.connected)
            continue;
        auto vis = st->visible_targets.find(vid);
        const bool known =
            vis != st->visible_targets.end() && vis->second.count(subject.player_id) != 0;
        // 外圈只继续发给已经在看的人。离开后再回来，要走进进入范围才重新发 ENTER。
        // 原先在看、现在却接不上的，先给两边发 LEAVE，不能把链接悄悄丢掉。
        if (!known && fresh.count(vid) == 0) {
            if (old.count(vid) != 0) {
                notify_leave(subject, rit->second);
                notify_leave(rit->second, subject);
                ++left;
                erase_visible(vid, subject.player_id);
                erase_visible(subject.player_id, vid);
                erase_watcher(vid, subject.player_id);
            }
            continue;
        }
        live.insert(vid);
        st->visible_targets[vid].insert(subject.player_id);
        if (!known) {
            EmitTo(st, batch, map_id, rit->second, 1, subject);
            StampEnter(st, batch, subject);
            ServerStats::aoi_sub_enter.fetch_add(1, std::memory_order_relaxed);
        } else if (AllowMoveAoi(st, rit->second, subject, now_ms)) {
            EmitTo(st, batch, map_id, rit->second, 2, subject);
            ServerStats::aoi_move_events.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (live.empty())
        st->watchers.erase(subject.player_id);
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

