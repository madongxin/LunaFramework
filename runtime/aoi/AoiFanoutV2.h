#pragma once

/**
 * @file AoiFanoutV2.h
 * @brief AOI 可见集合选择 v2：按距离排序 + cap/slack 滞回
 *
 * SelectVisible 不依赖 socket；距离近优先，同距 id 小优先。
 * 已 notified 且仍 in_leave 的优先保留；不足 N-slack 时按名次补到 N。
 * 协作：MapRuntime DesiredVisible / RefreshViewers。
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

/** 可见集合选择。距离近的在前；id 小的优先。不依赖 socket。 */
struct AoiCand {
    uint64_t id = 0;
    float d2 = 0;
    bool in_enter = false;
    bool in_leave = false;
    bool in_notified = false;
};

std::vector<uint64_t> SelectVisible(std::vector<AoiCand> cands, int cap, int slack);

namespace aoi {

// 仅用于离开半径内的邻居。进入半径由格子判定，已通知状态由各自的订阅表提供。
AoiCand SubscriptionCandidate(uint64_t id, float dx, float dz, bool in_enter, bool notified);


// 候选可以只带 id 和距离平方，也可以携带完整实体快照。同距时统一按 id 取舍。
template <typename Candidate>
bool Nearer(const Candidate &a, const Candidate &b) {
    if (a.d2 < b.d2)
        return true;
    if (b.d2 < a.d2)
        return false;
    return a.id < b.id;
}

// 只截断超出上限的部分。保留区间不做全排序，避免改变快照的输出顺序。
template <typename Candidate>
void LimitNearest(std::vector<Candidate> &candidates, std::size_t cap) {
    if (candidates.size() <= cap)
        return;
    std::nth_element(candidates.begin(), candidates.begin() + static_cast<std::ptrdiff_t>(cap),
                     candidates.end(), Nearer<Candidate>);
    candidates.resize(cap);
}

} // namespace aoi
