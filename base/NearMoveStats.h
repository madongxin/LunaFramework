#pragma once

#include <atomic>
#include <cstdint>

// 只统计等待到达诊断水位的近距实体。按每轮实体次数计数，不代表独立人数。
namespace near_move {
inline std::atomic<uint64_t> budget_wait{0};
inline std::atomic<uint64_t> slot_wait{0};
inline std::atomic<uint64_t> picked{0};
}  // namespace near_move
