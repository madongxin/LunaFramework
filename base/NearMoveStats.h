#pragma once

#include <atomic>
#include <cstdint>

// 只统计等待到达诊断水位的近距实体。按每轮实体次数计数，不代表独立人数。
namespace near_move {
inline std::atomic<uint64_t> budget_wait{0};
inline std::atomic<uint64_t> slot_wait{0};
inline std::atomic<uint64_t> picked{0};
// P0-02 调度与预算等待观测：入槽到 Pick 年龄、预算不足等待时长、近/远层实际写出间隔
inline std::atomic<uint64_t> pick_age_ms_sum{0};
inline std::atomic<uint64_t> pick_age_count{0};
inline std::atomic<uint64_t> budget_wait_ms_sum{0};
inline std::atomic<uint64_t> budget_wait_ms_count{0};
inline std::atomic<uint64_t> near_write_gap_ms_sum{0};
inline std::atomic<uint64_t> near_write_gap_count{0};
inline std::atomic<uint64_t> far_write_gap_ms_sum{0};
inline std::atomic<uint64_t> far_write_gap_count{0};
}  // namespace near_move
