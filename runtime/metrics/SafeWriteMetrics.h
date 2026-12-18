#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string_view>

namespace safe_write {
inline std::atomic<uint64_t> throttle{0};
inline std::atomic<uint64_t> force{0};
inline std::atomic<uint64_t> logout{0};
inline std::atomic<uint64_t> leave{0};
inline std::atomic<uint64_t> other{0};
inline std::atomic<uint64_t> ok{0};
inline std::atomic<uint64_t> skipped{0};
inline std::atomic<uint64_t> failed{0};
inline std::atomic<uint64_t> sql_ok{0};
inline std::atomic<uint64_t> sql_failed{0};
inline std::atomic<uint64_t> stationary_skipped{0};

// 原因来自多个入口，固定分类避免把动态文本导出为指标标签。
inline void Attempt(const char *reason) {
    const std::string_view r = reason ? reason : "";
    auto &counter = r == "throttle" ? throttle : r == "force" ? force :
                    r == "logout" ? logout : r == "leave_map" ? leave : other;
    counter.fetch_add(1, std::memory_order_relaxed);
}

inline void Result(bool success, bool skip) {
    auto &counter = skip ? skipped : success ? ok : failed;
    counter.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace safe_write
