#pragma once

/**
 * 锁等待采样。LUNASERVER_LOCK_WAIT_METRICS 未设或不是 1 时什么都不记，
 * 也不注册新的指标名。
 */

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>

namespace luna {
namespace base {

inline bool LockWaitMetricsEnabled() {
    static const int enabled = [] {
        const char *v = std::getenv("LUNASERVER_LOCK_WAIT_METRICS");
        return v && v[0] == '1' && v[1] == '\0';
    }();
    return enabled != 0;
}

namespace lock_wait_detail {

constexpr int kSlots = 8;
constexpr int kBoundsN = 7;
constexpr long kBounds[kBoundsN] = {1, 2, 5, 10, 20, 50, 100};

struct Table {
    std::atomic<const char *> names[kSlots]{};
    std::atomic<uint64_t> bucket[kSlots][kBoundsN + 1]{};
    std::atomic<uint64_t> count[kSlots]{};
    std::atomic<uint64_t> sum_ms[kSlots]{};
};

inline Table &Samples() {
    static Table table;
    return table;
}

inline bool SameName(const char *a, const char *b) {
    if (a == b)
        return true;
    if (!a || !b)
        return false;
    return std::strcmp(a, b) == 0;
}

inline int Claim(const char *name) {
    if (!name || !*name)
        return -1;
    Table &t = Samples();
    for (int i = 0; i < kSlots; ++i) {
        const char *cur = t.names[i].load(std::memory_order_acquire);
        if (SameName(cur, name))
            return i;
        if (cur == nullptr &&
            t.names[i].compare_exchange_strong(cur, name, std::memory_order_acq_rel))
            return i;
        if (SameName(cur, name))
            return i;
    }
    return -1;
}

inline void Note(const char *name, long ms) {
    if (ms < 0)
        ms = 0;
    const int slot = Claim(name);
    if (slot < 0)
        return;
    Table &t = Samples();
    int bi = kBoundsN;
    for (int i = 0; i < kBoundsN; ++i) {
        if (ms <= kBounds[i]) {
            bi = i;
            break;
        }
    }
    for (int i = bi; i <= kBoundsN; ++i)
        t.bucket[slot][i].fetch_add(1, std::memory_order_relaxed);
    t.count[slot].fetch_add(1, std::memory_order_relaxed);
    t.sum_ms[slot].fetch_add(static_cast<uint64_t>(ms), std::memory_order_relaxed);
}

}  // namespace lock_wait_detail

inline std::string LockWaitPrometheusText() {
    if (!LockWaitMetricsEnabled())
        return {};
    const lock_wait_detail::Table &t = lock_wait_detail::Samples();
    std::ostringstream os;
    bool any = false;
    for (int s = 0; s < lock_wait_detail::kSlots; ++s) {
        const char *name = t.names[s].load(std::memory_order_acquire);
        if (!name)
            continue;
        if (!any) {
            os << "# HELP lunaserver_lock_wait_ms Time blocked before the named mutex. Unit: milliseconds.\n"
               << "# TYPE lunaserver_lock_wait_ms histogram\n";
            any = true;
        }
        const uint64_t n = t.count[s].load(std::memory_order_relaxed);
        const uint64_t sum = t.sum_ms[s].load(std::memory_order_relaxed);
        for (int i = 0; i < lock_wait_detail::kBoundsN; ++i) {
            os << "lunaserver_lock_wait_ms_bucket{name=\"" << name << "\",le=\""
               << lock_wait_detail::kBounds[i] << "\"} "
               << t.bucket[s][i].load(std::memory_order_relaxed) << "\n";
        }
        os << "lunaserver_lock_wait_ms_bucket{name=\"" << name << "\",le=\"+Inf\"} "
           << t.bucket[s][lock_wait_detail::kBoundsN].load(std::memory_order_relaxed) << "\n";
        os << "lunaserver_lock_wait_ms_sum{name=\"" << name << "\"} " << sum << "\n";
        os << "lunaserver_lock_wait_ms_count{name=\"" << name << "\"} " << n << "\n";
    }
    return os.str();
}

class LockWaitProbe {
public:
    explicit LockWaitProbe(const char *name)
        : name_(name), armed_(LockWaitMetricsEnabled()) {
        if (armed_)
            t0_ = std::chrono::steady_clock::now();
    }
    ~LockWaitProbe() {
        if (!armed_)
            return;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0_)
                            .count();
        std::fprintf(stderr, "lock_wait name=%s ms=%ld\n", name_ ? name_ : "",
                     static_cast<long>(ms));
        lock_wait_detail::Note(name_, static_cast<long>(ms));
    }
    LockWaitProbe(const LockWaitProbe &) = delete;
    LockWaitProbe &operator=(const LockWaitProbe &) = delete;

private:
    const char *name_;
    bool armed_;
    std::chrono::steady_clock::time_point t0_{};
};

}  // namespace base
}  // namespace luna
