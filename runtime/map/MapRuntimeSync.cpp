/** 呈现位置同步。按原配置选择可见集合、统一订阅或半径判断路径。 */
#include "MapRuntime.h"
#include "MapPresent.h"
#include "MapRuntimeInternal.h"

#include "AoiEvidence.h"
#include "AoiFanoutV2.h"
#include "AoiLeaveReason.h"
#include "AoiMembership.h"
#include "MoveSendConfig.h"
#include "ServerStats.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <utility>
#include <vector>

using namespace map_runtime_internal;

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
            const bool in_enter = InCellRadius(*st, viewer.PresentedX(), viewer.PresentedZ(),
                                               eit->second.PresentedX(), eit->second.PresentedZ(), enter_r);
            auto nit = book.find(id);
            const bool notified =
                nit != book.end() && nit->second.pending != InstanceState::AoiPending::Leave;
            cands.push_back(aoi::SubscriptionCandidate(id, dx, dz, in_enter, notified));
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
