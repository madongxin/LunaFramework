#pragma once
#include <cstdint>

namespace game_tcp_gateway_internal {
// 连接线程采样，巡检只在锁内复制。分清实体等待、当前停放帧和内核积压。
struct MoveHoldTrace {
    int64_t last_commit_ms = 0;
    int64_t sampled_ms = 0;
    int64_t frame_age_ms = 0;
    int unsent = 0, buffered = 0;
    uint64_t swaps = 0, replacements = 0;
    bool partial = false;
    void Complete(int64_t now, bool committed, int bytes) {
        sampled_ms = 0;
        if (committed) {
            last_commit_ms = now;
            swaps = replacements = 0;
        } else if (bytes < 0)
            ++swaps;
        else
            ++replacements;
    }
};
}  // namespace game_tcp_gateway_internal
