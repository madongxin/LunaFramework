#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string_view>

namespace aoi_velocity {
inline std::atomic<uint64_t> start{0};
inline std::atomic<uint64_t> speed{0};
inline std::atomic<uint64_t> turn{0};
inline std::atomic<uint64_t> protected_turn{0};
inline std::atomic<uint64_t> candidate{0};
inline std::atomic<uint64_t> deferred{0};

}  // namespace aoi_velocity
