/** 记录离场写入失败、恢复和放弃的结果，供诊断与统计查询使用。 */
#include "AoiEvidenceDetail.h"

#include <algorithm>

using namespace aoi_evidence_detail;

void AoiNoteLeaveWriteFail(uint64_t viewer_id, uint64_t subject_id, int64_t now_ms) {
    g_leave_fail.fetch_add(1, std::memory_order_relaxed);
    if (viewer_id == 0 || subject_id == 0)
        return;
    std::lock_guard<std::mutex> lk(g_mu);
    auto &at = g_leave_fail_since[PairKey{viewer_id, subject_id}];
    if (at == 0)
        at = now_ms > 0 ? now_ms : 1;
}

bool AoiTakeLeaveFail(uint64_t viewer_id, uint64_t subject_id, int64_t now_ms,
                      bool record_recovery) {
    if (viewer_id == 0 || subject_id == 0)
        return false;
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_leave_fail_since.find(PairKey{viewer_id, subject_id});
    if (it == g_leave_fail_since.end())
        return false;
    if (record_recovery) {
        const int64_t dt = now_ms > it->second ? now_ms - it->second : 0;
        g_leave_recovered.fetch_add(1, std::memory_order_relaxed);
        g_leave_recover_ms.push_back(dt);
        KeepTail(&g_leave_recover_ms, 4096);
    }
    g_leave_fail_since.erase(it);
    return true;
}

void AoiCountLeaveDrop(AoiLeaveDropReason reason) {
    const int idx = static_cast<int>(reason);
    if (idx < 0 || idx >= static_cast<int>(AoiLeaveDropReason::Count))
        return;
    g_leave_drop[idx].fetch_add(1, std::memory_order_relaxed);
    if (reason == AoiLeaveDropReason::ViewerOffline)
        g_leave_dropped_offline.fetch_add(1, std::memory_order_relaxed);
    if (reason == AoiLeaveDropReason::GivenUp)
        g_leave_give_up.fetch_add(1, std::memory_order_relaxed);
}

uint64_t AoiLeaveDropCount(AoiLeaveDropReason reason) {
    const int idx = static_cast<int>(reason);
    if (idx < 0 || idx >= static_cast<int>(AoiLeaveDropReason::Count))
        return 0;
    return g_leave_drop[idx].load(std::memory_order_relaxed);
}

void AoiMeasureLeaveInconsistent(
    const std::vector<std::pair<uint64_t, uint64_t>> &queued_viewer_subject) {
    std::unordered_set<PairKey, PairHash> queued;
    queued.reserve(queued_viewer_subject.size());
    for (const auto &row : queued_viewer_subject)
        queued.insert(PairKey{row.first, row.second});
    uint64_t missing = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (const auto &kv : g_leave_fail_since) {
            if (queued.count(kv.first) == 0)
                ++missing;
        }
    }
    g_leave_inconsistent.store(missing, std::memory_order_relaxed);
}

uint64_t AoiLeavePendingInconsistent() {
    return g_leave_inconsistent.load(std::memory_order_relaxed);
}

void AoiNoteLeaveWriteOk(uint64_t viewer_id, uint64_t subject_id, int64_t now_ms) {
    if (!AoiTakeLeaveFail(viewer_id, subject_id, now_ms, true))
        return;
    AoiCountLeaveDrop(AoiLeaveDropReason::Acked);
}

void AoiNoteLeaveGiveUp(uint64_t viewer_id, uint64_t subject_id) {
    if (viewer_id == 0 || subject_id == 0)
        return;
    AoiTakeLeaveFail(viewer_id, subject_id, 0, false);
    AoiCountLeaveDrop(AoiLeaveDropReason::GivenUp);
}

int64_t AoiLeaveFailSince(uint64_t viewer_id, uint64_t subject_id) {
    if (viewer_id == 0 || subject_id == 0)
        return 0;
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_leave_fail_since.find(PairKey{viewer_id, subject_id});
    if (it == g_leave_fail_since.end())
        return 0;
    return it->second;
}

void AoiNoteLeaveDroppedOffline(uint64_t viewer_id, uint64_t subject_id) {
    if (!AoiTakeLeaveFail(viewer_id, subject_id, 0, false))
        return;
    AoiCountLeaveDrop(AoiLeaveDropReason::ViewerOffline);
}

void AoiDropViewerLeavePending(uint64_t viewer_id) {
    if (viewer_id == 0)
        return;
    std::vector<uint64_t> subjects;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (const auto &kv : g_leave_fail_since) {
            if (kv.first.viewer == viewer_id)
                subjects.push_back(kv.first.subject);
        }
    }
    for (uint64_t subject : subjects) {
        if (AoiTakeLeaveFail(viewer_id, subject, 0, false))
            AoiCountLeaveDrop(AoiLeaveDropReason::ViewerOffline);
    }
}

int AoiLeavePendingForViewer(uint64_t viewer_id) {
    std::lock_guard<std::mutex> lk(g_mu);
    int n = 0;
    for (const auto &kv : g_leave_fail_since) {
        if (kv.first.viewer == viewer_id)
            ++n;
    }
    return n;
}

int AoiLeavePendingCount() {
    std::lock_guard<std::mutex> lk(g_mu);
    return static_cast<int>(g_leave_fail_since.size());
}

uint64_t AoiLeaveGivenUpCount() { return g_leave_give_up.load(std::memory_order_relaxed); }

uint64_t AoiLeaveDroppedOfflineCount() {
    return g_leave_dropped_offline.load(std::memory_order_relaxed);
}
