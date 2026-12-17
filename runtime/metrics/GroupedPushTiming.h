#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <ostream>

namespace grouped_push {
enum Path { Publisher, Combat, Other, Paths };
enum Stage { Route, Build, Rpc, Result, Stages };
using Clock = std::chrono::steady_clock;

struct Row {
    std::atomic<uint64_t> count{0}, ns{0};
    void Note(uint64_t elapsed) {
        count.fetch_add(1, std::memory_order_relaxed);
        ns.fetch_add(elapsed, std::memory_order_relaxed);
    }
};
inline Row times[Paths][Stages];

// 准入、解析与分组每次入口计一次。其余按目标网关计数，失败返回也记处理耗时。
class Timer {
public:
    explicit Timer(Path path) : path_(path) {}
    void Finish(Stage stage) {
        const auto end = Clock::now();
        times[path_][stage].Note(
            std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin_).count());
        begin_ = end;
    }
private:
    Path path_;
    Clock::time_point begin_ = Clock::now();
};

inline void Export(std::ostream &os) {
    constexpr const char *paths[] = {"publisher", "combat", "other"};
    constexpr const char *stages[] = {"route", "build", "rpc", "result"};
    for (const bool duration : {false, true}) {
        const char *name = duration ? "lunaserver_grouped_push_ns_total" :
                                      "lunaserver_grouped_push_samples_total";
        os << "# HELP " << name << (duration ? " Stage time in nanoseconds.\n" : " Stage invocations.\n")
           << "# TYPE " << name << " counter\n";
        for (int i = 0; i < Paths; ++i)
            for (int j = 0; j < Stages; ++j) {
                auto &row = times[i][j];
                os << name << "{path=\"" << paths[i] << "\",stage=\"" << stages[j] << "\"} "
                   << (duration ? row.ns : row.count).load(std::memory_order_relaxed) << '\n';
            }
    }
}
}  // namespace grouped_push
