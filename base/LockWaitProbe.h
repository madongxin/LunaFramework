#pragma once

/**
 * 锁等待采样。LUNASERVER_LOCK_WAIT_METRICS 未设或不是 1 时什么都不记，
 * 也不注册新的指标名。
 */

#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace luna {
namespace base {

inline bool LockWaitMetricsEnabled() {
    static const int enabled = [] {
        const char *v = std::getenv("LUNASERVER_LOCK_WAIT_METRICS");
        return v && v[0] == '1' && v[1] == '\0';
    }();
    return enabled != 0;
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
