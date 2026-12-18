#pragma once

/**
 * @file AoiPublishQueue.h
 * @brief AOI 发布队列辅助：满载时优先丢弃纯 MOVE 批；按静默挑选 MOVE 实体
 *
 * ShedAoiMoveBatches 超过 cap 时从最旧纯 MOVE 批开始丢，ENTER/LEAVE 批保留（可暂超 cap）。
 * PickAoiMoveEntities 优先最久未写出的实体。
 */

#include "MapRuntime.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <unordered_map>
#include <utility>
#include <vector>

/** 队列里只含 MOVE（op=2）的批次可以丢掉。ENTER/LEAVE 必须留下。 */
inline bool AoiBatchIsMoveOnly(const AoiPushBatch &batch) {
    for (const auto &ev : batch.events) {
        if (ev.op != 2)
            return false;
    }
    return true;
}

// 在 64 批硬上限之前留出提前排空调度余量（默认阈值 48 保持既有测试兼容，发布线程可配置更低阈值降低批年龄）。
// 可靠事件（ENTER/LEAVE）始终立即唤醒，不参与等待。
inline bool AoiReadyToDrain(const std::deque<AoiPushBatch> &q, bool early,
                            size_t early_threshold = 48) {
    if (early && early_threshold > 0 && q.size() >= early_threshold)
        return true;
    return std::any_of(q.begin(), q.end(), [](const AoiPushBatch &b) {
        return !AoiBatchIsMoveOnly(b);
    });
}

// 发布时仍按同一时间窗抽样。入队只合并纯 MOVE，可靠批、换线、会话和实体代际均为边界。
inline constexpr int64_t kAoiMoveSampleMs = 200;

inline bool SameMoveStream(const AoiRecipientEvent &a, const AoiRecipientEvent &b) {
    return a.recipient_id == b.recipient_id && a.snapshot.player_id == b.snapshot.player_id &&
           a.gateway_instance_id == b.gateway_instance_id && a.session_id == b.session_id &&
           a.notify_version == b.notify_version &&
           a.snapshot.membership_epoch == b.snapshot.membership_epoch;
}

// 调用方持有 lane 锁。deque 尾插不移动已有批次，批内 vector 入队后不能增删。
// 碰到可靠批、换图、出队或淘汰前清空索引，避免跨生命周期合并和悬空指针。
class AoiPendingMoves {
    std::unordered_map<uint64_t, std::unordered_map<uint64_t, AoiRecipientEvent *>> pending_;
    uint64_t map_ = 0;
public:
    void Clear() {
        pending_.clear();
        map_ = 0;
    }

    size_t Append(std::deque<AoiPushBatch> &q, AoiPushBatch batch, size_t cap) {
        if (batch.events.empty())
            return 0;
        if (map_ != batch.map_instance_id || q.empty())
            Clear();
        if (!batch.map_instance_id || !AoiBatchIsMoveOnly(batch) || q.size() >= cap) {
            Clear();
            q.push_back(std::move(batch));
            return 0;
        }
        map_ = batch.map_instance_id;
        const size_t before = batch.events.size();
        size_t keep = 0;
        for (auto &ev : batch.events) {
            auto &prev = pending_[ev.recipient_id][ev.snapshot.player_id];
            const int64_t t = ev.snapshot.last_move_server_ms;
            if (prev && SameMoveStream(*prev, ev) && t > 0 &&
                prev->snapshot.last_move_server_ms > 0 &&
                t - prev->snapshot.last_move_server_ms < kAoiMoveSampleMs) {
                // 原批入队时间不变，连续更新不能推迟已有发送期限。
                if (ev.snapshot.state_seq >= prev->snapshot.state_seq)
                    *prev = std::move(ev);
                continue;
            }
            if (keep != static_cast<size_t>(&ev - batch.events.data()))
                batch.events[keep] = std::move(ev);
            prev = &batch.events[keep++];
        }
        batch.events.resize(keep);
        if (keep)
            q.push_back(std::move(batch));
        return before - keep;
    }
};

/**
 * 批次超过 cap 时，从最旧的一批开始丢掉纯 MOVE 批次。
 * 队列里只剩带 ENTER/LEAVE 的批次时停止，允许暂时超过 cap。
 * 返回丢掉的事件数。
 */
inline size_t ShedAoiMoveBatches(std::deque<AoiPushBatch> *q, size_t cap) {
    if (!q)
        return 0;
    size_t shed = 0;
    while (q->size() > cap) {
        auto it = q->begin();
        for (; it != q->end(); ++it) {
            if (AoiBatchIsMoveOnly(*it))
                break;
        }
        if (it == q->end())
            break;
        shed += it->events.size();
        q->erase(it);
    }
    return shed;
}

struct AoiMoveCandidate {
    uint64_t entity_id = 0;
    int64_t last_sent_ms = 0;
};

/** 一帧里最多保留 max_n 个 MOVE，优先最久没有写出的实体。 */
inline std::vector<uint64_t> PickAoiMoveEntities(std::vector<AoiMoveCandidate> candidates,
                                                 size_t max_n) {
    std::vector<uint64_t> out;
    if (max_n == 0 || candidates.empty())
        return out;
    if (candidates.size() > max_n) {
        std::partial_sort(candidates.begin(),
                          candidates.begin() + static_cast<std::ptrdiff_t>(max_n), candidates.end(),
                          [](const AoiMoveCandidate &a, const AoiMoveCandidate &b) {
                              if (a.last_sent_ms != b.last_sent_ms)
                                  return a.last_sent_ms < b.last_sent_ms;
                              return a.entity_id < b.entity_id;
                          });
        candidates.resize(max_n);
    }
    out.reserve(candidates.size());
    for (const auto &c : candidates)
        out.push_back(c.entity_id);
    return out;
}
