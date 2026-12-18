#pragma once

#include <cmath>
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

    /**
     * @brief 计算相对上次已成功落库坐标的累计位移，并判断是否需要标脏落库。
     * @return true 表示尚未落库、已切图或累计位移 >= min_delta；false 表示坐标无实质变化可跳过。
     */
    static bool HasChangedSincePersist(bool has_persisted, uint64_t persisted_tpl, float px,
                                       float py, float pz, uint64_t cur_tpl, float cx, float cy,
                                       float cz, float min_delta, float *dist_out) {
        if (!has_persisted || persisted_tpl != cur_tpl) {
            if (dist_out)
                *dist_out = 1e9f;
            return true;
        }
        const float dx = cx - px;
        const float dy = cy - py;
        const float dz = cz - pz;
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (dist_out)
            *dist_out = d;
        return d >= min_delta;
    }
};
