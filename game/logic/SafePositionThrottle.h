#pragma once

#include <cstdint>

// 由 GameLogic::mu_ 保护。只合并普通移动，进图可重置节流，强制刷写绕过限流。
struct SafePositionThrottle {
    int64_t last_flush_ms = 0;
    uint64_t revision = 0;
    bool queued = false;

    bool Reserve(int64_t now, int64_t interval, int64_t minimum, bool far) {
        if (queued)
            return false;
        const auto elapsed = now - last_flush_ms;
        if (last_flush_ms && elapsed >= 0 &&
            (elapsed < minimum || (!far && elapsed < interval)))
            return false;
        queued = true;
        last_flush_ms = now;
        return true;
    }

    void Reject() {
        queued = false;
        last_flush_ms = 0;
    }

    bool CanClear(uint64_t sent) const { return revision == sent; }
};
