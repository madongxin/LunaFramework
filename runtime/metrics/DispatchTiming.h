#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <ostream>

namespace dispatch_timing {
using Clock = std::chrono::steady_clock;
enum Kind { Other, Move, Skill, MailClaim, Snapshot, Enter, Leave, Count };
inline constexpr const char *names[] = {"other", "move", "release_skill", "mail_claim",
                                        "world_snapshot", "enter_map", "leave_map"};
static_assert(sizeof(names) / sizeof(*names) == Count);
struct Row {
    std::atomic<uint64_t> count{0}, us{0}, slow{0};
    void Note(uint64_t elapsed) {
        count.fetch_add(1, std::memory_order_relaxed);
        us.fetch_add(elapsed, std::memory_order_relaxed);
        if (elapsed > 20000)
            slow.fetch_add(1, std::memory_order_relaxed);
    }
};
inline Row queue[Count], worker[Count];
// 只在玩家队列的固定工作线程访问。每次取出任务时重置当前类型，
// 非 Dispatch 任务和异步完成回调归到 other，不继承上一条命令。
inline thread_local Kind current = Other, previous = Other;
inline std::atomic<uint64_t> preceding[Count]{};
// 每个 shard 固定一个 worker。仅计算紧邻前序任务的执行区间与本次排队区间的交集。
// 不把前序耗时全部归因给后来的请求，也不推断更早任务或异步等待。
inline thread_local Clock::time_point prior_start{}, prior_end{};
struct Overlap {
    std::atomic<uint64_t> count{0}, us{0};
};
inline Overlap overlap[Count][Count];

inline uint64_t Intersection(Clock::time_point a, Clock::time_point b,
                             Clock::time_point c, Clock::time_point d) {
    const auto left = a < c ? c : a;
    const auto right = b < d ? b : d;
    if (right <= left)
        return 0;
    return std::chrono::duration_cast<std::chrono::microseconds>(right - left).count();
}

inline void Finish(Clock::time_point start, Clock::time_point end) {
    prior_start = start;
    prior_end = end;
    worker[current].Note(std::chrono::duration_cast<std::chrono::microseconds>(end - start).count());
}

inline void NoteOverlap(Kind kind, Clock::time_point queued, Clock::time_point started) {
    const auto us = Intersection(prior_start, prior_end, queued, started);
    if (us) {
        auto &row = overlap[previous][kind];
        row.count.fetch_add(1, std::memory_order_relaxed);
        row.us.fetch_add(us, std::memory_order_relaxed);
    }
}
inline constexpr unsigned max_shards = 16;
inline std::atomic<uint64_t> depth_peak[max_shards + 1]{};
inline void Begin(unsigned index, uint64_t depth) {
    previous = current;
    current = Other;
    auto &peak = depth_peak[index < max_shards ? index : max_shards];
    auto old = peak.load(std::memory_order_relaxed);
    while (depth > old && !peak.compare_exchange_weak(old, depth, std::memory_order_relaxed)) {}
}
inline void Dispatch(Kind kind, uint64_t wait_us) {
    current = kind;
    queue[kind].Note(wait_us);
    if (wait_us > 20000)
        preceding[previous].fetch_add(1, std::memory_order_relaxed);
}
inline uint64_t Elapsed(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
}
inline void Export(std::ostream &os) {
    const char *keys[] = {"lunaserver_dispatch_samples_total", "lunaserver_dispatch_us_total",
                          "lunaserver_dispatch_over_20ms_total"};
    for (int j = 0; j < 3; ++j) {
        os << "# HELP " << keys[j] << " Dispatch stage count, time or slow samples.\n# TYPE "
           << keys[j] << " counter\n";
        for (int i = 0; i < Count; ++i) {
            for (int w = 0; w <= 1; ++w) {
                const auto &r = w ? worker[i] : queue[i];
                os << keys[j] << "{kind=\"" << names[i] << "\",stage=\""
                   << (w ? "worker" : "queue") << "\"} "
                   << (j == 0 ? r.count : (j == 1 ? r.us : r.slow)).load(std::memory_order_relaxed)
                   << '\n';
            }
        }
    }
    os << "# HELP lunaserver_dispatch_prior_total Previous task before waits over 20 ms. Not causality.\n"
          "# TYPE lunaserver_dispatch_prior_total counter\n";
    for (int i = 0; i < Count; ++i)
        os << "lunaserver_dispatch_prior_total{kind=\"" << names[i] << "\"} "
           << preceding[i].load(std::memory_order_relaxed) << '\n';
    for (const bool duration : {false, true}) {
        const char *name = duration ? "lunaserver_dispatch_overlap_us_total" :
                                      "lunaserver_dispatch_overlap_samples_total";
        os << "# HELP " << name << " Positive predecessor overlap for waits above 20ms."
           << (duration ? " Unit: us.\n" : " Unit: tasks.\n")
           << "# TYPE " << name << " counter\n";
        for (int i = 0; i < Count; ++i)
            for (int j = 0; j < Count; ++j) {
                auto &row = overlap[i][j];
                os << name << "{prior=\"" << names[i] << "\",kind=\"" << names[j] << "\"} "
                   << (duration ? row.us : row.count).load(std::memory_order_relaxed) << '\n';
            }
    }
    os << "# HELP lunaserver_dispatch_depth_peak Peak ready depth including dequeued task. Shard 16 groups indices >=16.\n"
          "# TYPE lunaserver_dispatch_depth_peak gauge\n";
    for (unsigned i = 0; i <= max_shards; ++i)
        os << "lunaserver_dispatch_depth_peak{shard=\"" << i << "\"} "
           << depth_peak[i].load(std::memory_order_relaxed) << '\n';
}
}  // namespace dispatch_timing
