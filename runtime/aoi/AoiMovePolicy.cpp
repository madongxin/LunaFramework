#include "AoiMovePolicy.h"

#include <algorithm>

namespace aoi {

int RemainingMoveBytes(int ceiling, int used, int control, int budget, int floor_percent,
                       bool enforce) {
    int remain = ceiling - used;
    if (enforce) {
        // 控制帧占用同窗口；位置额度不低于 floor%。
        const int floor = budget * floor_percent / 100;
        int after_control = ceiling - control - used;
        if (after_control < floor - used)
            after_control = floor - used;
        if (after_control < 0)
            after_control = 0;
        remain = after_control;
    }
    if (remain < 0)
        remain = 0;
    return remain;
}

int MoveEventLimit(int remain, int est_bytes, int max_n, bool legacy, int64_t oldest,
                   int header_bytes) {
    int limit = 0;
    if (legacy) {
        const bool force = oldest >= 1000;
        if (force)
            limit = remain >= est_bytes ? max_n : 1;
        else if (remain >= est_bytes)
            limit = std::min(max_n, remain / est_bytes);
        if (force && remain < est_bytes)
            limit = std::max(limit, 1);
    } else if (remain >= est_bytes + header_bytes) {
        limit = (remain - header_bytes) / est_bytes;
        if (limit > max_n)
            limit = max_n;
    }
    return limit;
}

std::vector<MoveCandidate> PickLegacy(std::vector<MoveCandidate> &cands, int limit) {
    std::vector<MoveCandidate> chosen;
    const int take_n = std::min(limit, static_cast<int>(cands.size()));
    std::partial_sort(cands.begin(), cands.begin() + take_n, cands.end(),
                      [](const MoveCandidate &a, const MoveCandidate &b) {
                          if (a.gap != b.gap)
                              return a.gap > b.gap;
                          return a.id < b.id;
                      });
    chosen.assign(cands.begin(), cands.begin() + take_n);
    return chosen;
}

std::vector<MoveCandidate> PickByLayer(std::vector<MoveCandidate> &near,
                                       std::vector<MoveCandidate> &far, int limit, int near_percent,
                                       int64_t near_priority_ms) {
    // 近层先取，远层用不完的名额还给近层。层内依次比较尝试次数、静默时间和 id。
    std::vector<MoveCandidate> chosen;
    auto better = [](const MoveCandidate &a, const MoveCandidate &b) {
        // 超时实体按真正的入槽时间轮转，避免曾经停放的帧被新流量一直挤掉。
        if (a.hard != b.hard)
            return a.hard;
        if (a.hard && a.pending_ms != b.pending_ms)
            return a.pending_ms > b.pending_ms;
        if (a.attempts != b.attempts)
            return a.attempts < b.attempts;
        if (a.gap != b.gap)
            return a.gap > b.gap;
        return a.id < b.id;
    };
    int near_take = static_cast<int>(near.size());
    int far_take = static_cast<int>(far.size());
    if (!near.empty()) {
        near_take = std::max(1, limit * near_percent / 100);
        if (near_take > limit)
            near_take = limit;
        if (near_take > static_cast<int>(near.size()))
            near_take = static_cast<int>(near.size());
        far_take = limit - near_take;
        if (far_take > static_cast<int>(far.size())) {
            near_take = std::min(static_cast<int>(near.size()),
                                 near_take + (far_take - static_cast<int>(far.size())));
            far_take = static_cast<int>(far.size());
        }
    } else {
        near_take = 0;
        far_take = std::min(limit, static_cast<int>(far.size()));
    }
    // 只有一个名额时，近层最低配额会永久吃掉远层。借用一个已有名额，不追加字节。
    if (far_take == 0 && near_take > 0 && !far.empty()) {
        const auto &oldest_far = *std::min_element(far.begin(), far.end(), better);
        const auto &oldest_near = *std::min_element(near.begin(), near.end(), better);
        if (oldest_far.hard && (near_take > 1 || better(oldest_far, oldest_near))) {
            --near_take;
            ++far_take;
        }
    }
    if (near_take > 0) {
        // 层间配额和远层超时借位已确定。只重排近层的普通候选，硬超时仍最优先。
        auto near_first = [&](const MoveCandidate &a, const MoveCandidate &b) {
            if (near_priority_ms > 0 && !a.hard && !b.hard &&
                (a.pending_ms >= near_priority_ms || b.pending_ms >= near_priority_ms) &&
                a.pending_ms != b.pending_ms)
                return a.pending_ms > b.pending_ms;
            return better(a, b);
        };
        std::partial_sort(near.begin(), near.begin() + near_take, near.end(), near_first);
        chosen.insert(chosen.end(), near.begin(), near.begin() + near_take);
    }
    if (far_take > 0) {
        std::partial_sort(far.begin(), far.begin() + far_take, far.end(), better);
        chosen.insert(chosen.end(), far.begin(), far.begin() + far_take);
    }
    return chosen;
}

}  // namespace aoi
