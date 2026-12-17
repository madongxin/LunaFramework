#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string_view>

namespace aoi_publish {
inline std::atomic<uint64_t> move_input{0};
inline std::atomic<uint64_t> merged{0};
inline std::atomic<uint64_t> sampled_out{0};
inline std::atomic<uint64_t> suppressed{0};
inline std::atomic<uint64_t> drains{0};
inline std::atomic<uint64_t> pressure{0};
inline std::atomic<uint64_t> oldest_ms{0};
inline std::atomic<uint64_t> worker_us{0};
inline std::atomic<uint64_t> push_calls{0};
inline std::atomic<uint64_t> push_us{0};

inline void Drain(int64_t age, bool early) {
    drains.fetch_add(1, std::memory_order_relaxed);
    if (age > 0)
        oldest_ms.fetch_add(age, std::memory_order_relaxed);
    if (early)
        pressure.fetch_add(1, std::memory_order_relaxed);
}

using Clock = std::chrono::steady_clock;
inline void Elapsed(std::atomic<uint64_t> &sum, Clock::time_point start) {
    using namespace std::chrono;
    sum.fetch_add(duration_cast<microseconds>(Clock::now() - start).count(),
                  std::memory_order_relaxed);
}

}  // namespace aoi_publish
