/**
 * @file MapRuntimeInterest.cpp
 * @brief MapRuntime：观察者订阅、兴趣集清理和推送事件组装
 */

#include "MapRuntime.h"
#include "MapRuntimeInternal.h"
#include "AoiEvidence.h"
#include "AoiLeaveReason.h"
#include "AoiMembership.h"
#include "MoveSendConfig.h"
#include "ServerStats.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace map_runtime_internal;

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
