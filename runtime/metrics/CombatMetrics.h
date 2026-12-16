#pragma once

#include <atomic>
#include <cstdint>

// 每个进程独立累计，不附带玩家 ID 或地图 ID。只用于观测，不参与同步和玩法判定。
namespace combat_metrics {
inline std::atomic<uint64_t> skill_requests{0};
inline std::atomic<uint64_t> skill_success{0};
inline std::atomic<uint64_t> skill_rejected{0};
inline std::atomic<uint64_t> skill_damage_events{0};
inline std::atomic<uint64_t> cast_recipients{0};
inline std::atomic<uint64_t> damage_recipients{0};
inline std::atomic<uint64_t> ticks{0};
inline std::atomic<uint64_t> tick_microseconds{0};
}  // namespace combat_metrics
