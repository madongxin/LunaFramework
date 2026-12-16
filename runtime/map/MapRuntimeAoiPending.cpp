/**
 * @file MapRuntimeAoiPending.cpp
 * @brief MapRuntime LEAVE/ENTER 可靠补发与 NoteAoiWrite（原样搬迁）
 */

#include "MapRuntime.h"
#include "MapLeavePending.h"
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

namespace map_runtime_internal {

int64_t LeaveRetryGapMs(int tries_sent) {
    if (tries_sent <= 1)
        return 1000;
    if (tries_sent == 2)
        return 2000;
    if (tries_sent == 3)
        return 4000;
    return 5000;
}

int64_t ViewerLeaveBackoffMs(int streak) {
    int64_t gap = 1000;
    const int n = streak < 1 ? 1 : streak;
    for (int i = 1; i < n; ++i) {
        if (gap >= 30000)
            return 30000;
        gap *= 2;
    }
    if (gap > 30000)
        gap = 30000;
    return gap;
}

int64_t EnterRetryGapMs(int tries_sent) {
    if (tries_sent <= 1)
        return 200;
    if (tries_sent == 2)
        return 1000;
    if (tries_sent == 3)
        return 2000;
    return 5000;
}

}  // namespace map_runtime_internal

using namespace map_runtime_internal;

void MapRuntime::RememberLeave(InstanceState *st, AoiPushBatch *batch, const MapEntity &subject,
                               int64_t now_ms) {
    if (!st || !batch || batch->events.empty() || subject.player_id == 0)
        return;
    auto &ev = batch->events.back();
    if (ev.op != 3 || ev.snapshot.player_id != subject.player_id || ev.recipient_id == 0)
        return;
    auto entered = st->enter_again.find(subject.player_id);
    if (entered != st->enter_again.end()) {
        entered->second.erase(ev.recipient_id);
        if (entered->second.empty())
            st->enter_again.erase(entered);
    }
    auto &again = st->leave_again[subject.player_id][ev.recipient_id];
    if (again.version == 0) {
        if (st->next_leave_version == 0)
            st->next_leave_version = 1;
        again.version = st->next_leave_version++;
        again.tries = 1;
        again.first_ms = now_ms;
    } else {
        again.tries += 1;
    }
    again.last_ms = now_ms;
    again.snap = subject;
    ev.notify_version = again.version;
    st->interest_version[subject.player_id][ev.recipient_id] = again.version;
}

void MapRuntime::StampEnter(InstanceState *st, AoiPushBatch *batch, const MapEntity &subject) {
    if (!st || !batch || batch->events.empty() || subject.player_id == 0)
        return;
    auto &ev = batch->events.back();
    if (ev.op != 1 || ev.snapshot.player_id != subject.player_id || ev.recipient_id == 0)
        return;
    uint64_t ver = ev.notify_version;
    if (ver == 0) {
        auto pending = st->enter_again.find(subject.player_id);
        if (pending != st->enter_again.end()) {
            auto it = pending->second.find(ev.recipient_id);
            if (it != pending->second.end() && it->second.version != 0)
                ver = it->second.version;
        }
    }
    if (ver == 0) {
        if (st->next_leave_version == 0)
            st->next_leave_version = 1;
        ver = st->next_leave_version++;
    }
    ev.notify_version = ver;
    auto &cur = st->interest_version[subject.player_id][ev.recipient_id];
    if (ver > cur)
        cur = ver;
}

void MapRuntime::DropPendingLeave(InstanceState *st, uint64_t viewer, uint64_t subject,
                                  AoiLeaveDropReason reason) {
    if (!st || viewer == 0 || subject == 0)
        return;
    bool removed_queue = false;
    auto sit = st->leave_again.find(subject);
    if (sit != st->leave_again.end()) {
        removed_queue = sit->second.erase(viewer) > 0;
        if (sit->second.empty())
            st->leave_again.erase(sit);
    }
    const bool removed_evidence =
        AoiTakeLeaveFail(viewer, subject, NowMs(), reason == AoiLeaveDropReason::Acked);
    if (removed_queue || removed_evidence)
        AoiCountLeaveDrop(reason);
}

void MapRuntime::RetryPendingLeaves(InstanceState *st, uint64_t map_id, int64_t now_ms,
                                    AoiPushBatch *batch) {
    if (!st || !batch)
        return;
    struct Due {
        int64_t last_ms = 0;
        uint64_t sid = 0;
        uint64_t vid = 0;
        bool correct = false;
    };
    std::vector<Due> due;
    struct Drop {
        uint64_t sid = 0;
        uint64_t vid = 0;
        AoiLeaveDropReason reason = AoiLeaveDropReason::GivenUp;
    };
    std::vector<Drop> drop;
    const int enter_r = ResolvedRadius(*st);
    const int leave_r = enter_r + std::max(0, AoiV2LeaveExtraCells());
    const int64_t max_age = AoiLeaveRetryMaxMs();
    for (const auto &sk : st->leave_again) {
        const uint64_t sid = sk.first;
        auto eit = st->entities.find(sid);
        const bool live = eit != st->entities.end() && eit->second.connected;
        for (const auto &vk : sk.second) {
            const uint64_t vid = vk.first;
            const auto &again = vk.second;
            auto vit = st->entities.find(vid);
            if (vit == st->entities.end() || !vit->second.connected) {
                drop.push_back(Drop{sid, vid, AoiLeaveDropReason::ViewerOffline});
                continue;
            }
            auto known = st->interest_version[sid].find(vid);
            if (known != st->interest_version[sid].end() && known->second > again.version) {
                drop.push_back(Drop{sid, vid, AoiLeaveDropReason::VersionSuperseded});
                continue;
            }
            int64_t first = AoiLeaveFailSince(vid, sid);
            if (first <= 0)
                first = again.first_ms > 0 ? again.first_ms : again.last_ms;
            if (first > 0 && now_ms >= first && now_ms - first >= max_age) {
                static int64_t leave_giveup_log_ms = 0;
                if (leave_giveup_log_ms == 0 || now_ms < leave_giveup_log_ms ||
                    now_ms - leave_giveup_log_ms >= 1000) {
                    leave_giveup_log_ms = now_ms;
                    LOG_WARN << "AOI leave retry expired viewer=" << vid << " subject=" << sid
                             << " age_ms=" << (now_ms - first);
                }
                ServerStats::aoi_leave_retry_expired.fetch_add(1, std::memory_order_relaxed);
                drop.push_back(Drop{sid, vid, AoiLeaveDropReason::GivenUp});
                continue;
            }
            const int unsent = AoiViewerUnsentBytes(vid);
            if (unsent > 16384) {
                auto &b = st->leave_backoff[vid];
                if (b.next_ms <= now_ms) {
                    if (b.streak < 16)
                        ++b.streak;
                    if (b.streak < 1)
                        b.streak = 1;
                    b.next_ms = now_ms + ViewerLeaveBackoffMs(b.streak);
                }
                continue;
            }
            auto bit = st->leave_backoff.find(vid);
            if (bit != st->leave_backoff.end() && bit->second.next_ms > now_ms)
                continue;
            if (live) {
                bool in_window = false;
                for (uint64_t id : NeighborhoodIdsRadius(*st, eit->second.PresentedX(),
                                                         eit->second.PresentedZ(), leave_r)) {
                    if (id == vid) {
                        in_window = true;
                        break;
                    }
                }
                if (in_window) {
                    Due d;
                    d.last_ms = again.last_ms;
                    d.sid = sid;
                    d.vid = vid;
                    d.correct = true;
                    due.push_back(d);
                    continue;
                }
            }
            if (now_ms - again.last_ms < LeaveRetryGapMs(again.tries))
                continue;
            Due d;
            d.last_ms = again.last_ms;
            d.sid = sid;
            d.vid = vid;
            due.push_back(d);
        }
    }
    std::sort(due.begin(), due.end(), [](const Due &a, const Due &b) {
        if (a.last_ms != b.last_ms)
            return a.last_ms < b.last_ms;
        if (a.sid != b.sid)
            return a.sid < b.sid;
        return a.vid < b.vid;
    });
    int sent = 0;
    for (const auto &d : due) {
        if (sent >= 32)
            break;
        auto sit = st->leave_again.find(d.sid);
        if (sit == st->leave_again.end() || sit->second.count(d.vid) == 0)
            continue;
        auto vit = st->entities.find(d.vid);
        auto eit = st->entities.find(d.sid);
        if (vit == st->entities.end() || !vit->second.connected)
            continue;
        const bool live = eit != st->entities.end() && eit->second.connected;
        MapEntity snap = live ? eit->second : sit->second[d.vid].snap;
        if (snap.player_id == 0)
            snap.player_id = d.sid;
        if (d.correct) {
            EmitTo(st, batch, map_id, vit->second, 1, snap);
            StampEnter(st, batch, snap);
            st->watchers[d.sid].insert(d.vid);
            st->visible_targets[d.vid].insert(d.sid);
            ServerStats::aoi_sub_enter.fetch_add(1, std::memory_order_relaxed);
            drop.push_back(Drop{d.sid, d.vid, AoiLeaveDropReason::BackInWindow});
        } else {
            EmitTo(st, batch, map_id, vit->second, 3, snap);
            ServerStats::aoi_sub_leave.fetch_add(1, std::memory_order_relaxed);
            CountAoiLeave(AoiLeaveReason::RetryResend, false);
            RememberLeave(st, batch, snap, now_ms);
        }
        ++sent;
    }
    for (const auto &item : drop)
        DropPendingLeave(st, item.vid, item.sid, item.reason);
}

void MapRuntime::RetryPendingEnters(InstanceState *st, uint64_t map_id, int64_t now_ms,
                                    AoiPushBatch *batch) {
    if (!st || !batch)
        return;
    struct Due {
        int64_t last_ms = 0;
        uint64_t sid = 0;
        uint64_t vid = 0;
    };
    std::vector<Due> due;
    std::vector<std::pair<uint64_t, uint64_t>> drop;
    const int leave_r = ResolvedRadius(*st) + std::max(0, AoiV2LeaveExtraCells());
    const int64_t max_age = AoiLeaveRetryMaxMs();
    for (const auto &sk : st->enter_again) {
        const uint64_t sid = sk.first;
        auto eit = st->entities.find(sid);
        const bool live = eit != st->entities.end() && eit->second.connected;
        for (const auto &vk : sk.second) {
            const uint64_t vid = vk.first;
            const auto &again = vk.second;
            auto vit = st->entities.find(vid);
            if (!live || vit == st->entities.end() || !vit->second.connected) {
                drop.emplace_back(sid, vid);
                continue;
            }
            auto versions = st->interest_version.find(sid);
            if (versions != st->interest_version.end()) {
                auto known = versions->second.find(vid);
                if (known != versions->second.end() && known->second > again.version) {
                    drop.emplace_back(sid, vid);
                    continue;
                }
            }
            auto vis = st->visible_targets.find(vid);
            if (vis == st->visible_targets.end() || vis->second.count(sid) == 0) {
                drop.emplace_back(sid, vid);
                continue;
            }
            bool in_window = false;
            for (uint64_t id : NeighborhoodIdsRadius(*st, eit->second.PresentedX(),
                                                     eit->second.PresentedZ(), leave_r)) {
                if (id == vid) {
                    in_window = true;
                    break;
                }
            }
            if (!in_window) {
                drop.emplace_back(sid, vid);
                continue;
            }
            const int64_t first = again.first_ms > 0 ? again.first_ms : again.last_ms;
            if (first > 0 && now_ms - first >= max_age) {
                LOG_WARN << "AOI enter retry expired viewer=" << vid << " subject=" << sid
                         << " age_ms=" << (now_ms - first);
                drop.emplace_back(sid, vid);
                continue;
            }
            if (again.last_ms > 0 && now_ms - again.last_ms < EnterRetryGapMs(again.tries))
                continue;
            Due d;
            d.last_ms = again.last_ms;
            d.sid = sid;
            d.vid = vid;
            due.push_back(d);
        }
    }
    std::sort(due.begin(), due.end(), [](const Due &a, const Due &b) {
        if (a.last_ms != b.last_ms)
            return a.last_ms < b.last_ms;
        if (a.sid != b.sid)
            return a.sid < b.sid;
        return a.vid < b.vid;
    });
    int sent = 0;
    for (const auto &d : due) {
        if (sent >= 32)
            break;
        auto sit = st->enter_again.find(d.sid);
        if (sit == st->enter_again.end() || sit->second.count(d.vid) == 0)
            continue;
        auto vit = st->entities.find(d.vid);
        auto eit = st->entities.find(d.sid);
        if (vit == st->entities.end() || eit == st->entities.end() || !vit->second.connected ||
            !eit->second.connected)
            continue;
        const size_t before = batch->events.size();
        EmitTo(st, batch, map_id, vit->second, 1, eit->second);
        if (batch->events.size() == before)
            continue;
        auto &again = sit->second[d.vid];
        again.tries += 1;
        again.last_ms = now_ms;
        StampEnter(st, batch, eit->second);
        ++sent;
    }
    for (const auto &pair : drop) {
        auto cur = st->enter_again.find(pair.first);
        if (cur == st->enter_again.end())
            continue;
        cur->second.erase(pair.second);
        if (cur->second.empty())
            st->enter_again.erase(cur);
    }
}

void MapRuntime::NoteAoiWrite(uint64_t viewer_id, uint64_t subject_id, int op, bool ok,
                              uint64_t version) {
    if (viewer_id == 0 || subject_id == 0 || version == 0)
        return;
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto pit = player_map_.find(viewer_id);
        if (pit == player_map_.end())
            return;
        auto mit = maps_.find(pit->second);
        if (mit == maps_.end())
            return;
        st = mit->second;
    }
    auto inst = LockInst(st);
    if (!st || st->unloaded)
        return;
    auto vit = st->entities.find(viewer_id);
    const bool viewer_online = (vit != st->entities.end() && vit->second.connected);
    if (op == 3) {
        if (ok) {
            st->leave_backoff.erase(viewer_id);
            bool matched = false;
            auto pend = st->leave_again.find(subject_id);
            if (pend != st->leave_again.end()) {
                auto it = pend->second.find(viewer_id);
                matched = it != pend->second.end() && it->second.version == version;
            }
            if (matched) {
                DropPendingLeave(st.get(), viewer_id, subject_id, AoiLeaveDropReason::Acked);
            } else if (AoiTakeLeaveFail(viewer_id, subject_id, NowMs(), true)) {
                AoiCountLeaveDrop(AoiLeaveDropReason::Acked);
            }
        } else {
            // viewer 已离线时，迟到的异步写失败回调不应重新写入孤儿待补发记录或退避状态
            if (!viewer_online) {
                AoiCountLeaveDrop(AoiLeaveDropReason::ViewerOffline);
                return;
            }
            AoiNoteLeaveWriteFail(viewer_id, subject_id, NowMs());
            auto &b = st->leave_backoff[viewer_id];
            if (b.streak < 16)
                ++b.streak;
            b.next_ms = NowMs() + ViewerLeaveBackoffMs(b.streak);
        }
    }
    if (op == 1) {
        auto pend = st->enter_again.find(subject_id);
        if (ok) {
            if (pend != st->enter_again.end()) {
                auto it = pend->second.find(viewer_id);
                if (it != pend->second.end() && it->second.version == version) {
                    pend->second.erase(it);
                    if (pend->second.empty())
                        st->enter_again.erase(pend);
                }
            }
            if (AoiTakeLeaveFail(viewer_id, subject_id, NowMs(), false))
                AoiCountLeaveDrop(AoiLeaveDropReason::BackInWindow);
        } else {
            if (!viewer_online)
                return;
            const bool older = st->enter_again[subject_id].count(viewer_id) != 0 &&
                               st->enter_again[subject_id][viewer_id].version > version;
            if (!older) {
                auto &again = st->enter_again[subject_id][viewer_id];
                if (again.first_ms == 0)
                    again.first_ms = NowMs();
                if (again.tries == 0)
                    again.tries = 1;
                again.version = version;
                again.last_ms = NowMs();
                auto eit = st->entities.find(subject_id);
                if (eit != st->entities.end())
                    again.snap = eit->second;
            }
        }
    }
    if (!AoiV2VisibleSet())
        return;
    auto book = st->notified.find(viewer_id);
    if (book == st->notified.end())
        return;
    auto it = book->second.find(subject_id);
    if (it == book->second.end() || it->second.version != version)
        return;
    if (!ok)
        return;
    if (op == 3) {
        st->last_left_ms[viewer_id][subject_id] = NowMs();
        book->second.erase(it);
        if (book->second.empty())
            st->notified.erase(book);
    } else if (op == 1 && it->second.pending == InstanceState::AoiPending::Enter) {
        it->second.pending = InstanceState::AoiPending::None;
    }
}

int MapRuntime::LeavePendingCountForTest(uint64_t viewer_id) const {
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto pit = player_map_.find(viewer_id);
        if (pit == player_map_.end())
            return 0;
        auto mit = maps_.find(pit->second);
        if (mit == maps_.end() || !mit->second)
            return 0;
        st = mit->second;
    }
    auto inst = LockInst(st);
    auto book = st->notified.find(viewer_id);
    if (book == st->notified.end())
        return 0;
    int n = 0;
    for (const auto &kv : book->second) {
        if (kv.second.pending == InstanceState::AoiPending::Leave)
            ++n;
    }
    return n;
}
