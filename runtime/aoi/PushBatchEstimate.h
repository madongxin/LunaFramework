#pragma once

#include <atomic>
#include <cstdint>
#include <ostream>

// 只在所属 EventLoop 观测成功写入的普通推送。固定槽碰撞时结束上一组，
// 不缓存帧内容、不延迟发送。其他路径可能穿插控制帧，结果只用作实验估算。
namespace push_estimate {
struct Window {
    uint64_t conn = 0;
    int64_t start_us = 0;
    size_t bytes = 0;
    bool Observe(uint64_t id, int64_t now, size_t size, bool urgent) {
        if (urgent || !id || !size || size > 512) {
            bytes = 0;
            return false;
        }
        if (bytes && conn == id && now >= start_us && now - start_us <= 1000 &&
            bytes + size <= 1400) {
            bytes += size;
            return true;
        }
        conn = id;
        start_us = now;
        bytes = size;
        return false;
    }
};
inline std::atomic<uint64_t> eligible{0}, merged{0};
inline void Observe(uint64_t conn, int64_t now_us, size_t bytes, bool urgent) {
    thread_local Window slots[256];
    const bool fits = slots[conn % 256].Observe(conn, now_us, bytes, urgent);
    if (!urgent && conn && bytes && bytes <= 512)
        eligible.fetch_add(1, std::memory_order_relaxed);
    if (fits)
        merged.fetch_add(1, std::memory_order_relaxed);
}

inline void Export(std::ostream &os) {
    os << "# HELP lunaserver_push_small_total Ordinary push frames up to 512 bytes.\n"
          "# TYPE lunaserver_push_small_total counter\nlunaserver_push_small_total "
       << eligible.load(std::memory_order_relaxed)
       << "\n# HELP lunaserver_push_merge_candidate_total Additional frames fitting a simulated 1 ms, 1400 byte group. No sends delayed.\n"
          "# TYPE lunaserver_push_merge_candidate_total counter\nlunaserver_push_merge_candidate_total "
       << merged.load(std::memory_order_relaxed) << "\n";
}
}  // namespace push_estimate
