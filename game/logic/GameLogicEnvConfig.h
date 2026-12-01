#pragma once

/**
 * @file GameLogicEnvConfig.h
 * @brief GameLogic 业务环境变量（聊天配额、快照 AOI、安全坐标刷盘）
 */

#include "EnvConfig.h"

#include <cstdint>

/**
 * 名字: LUNASERVER_SNAPSHOT_AOI_MAX
 * 默认: 200；合法 1..4096；作用: 全量快照 AOI 实体上限；实验性: 否
 */
inline uint32_t SnapshotAoiMaxFromEnv(uint32_t fallback = 200) {
    const char *e = EnvRaw("LUNASERVER_SNAPSHOT_AOI_MAX");
    if (!e)
        return fallback;
    const int v = std::atoi(e);
    if (v > 0 && v <= 4096)
        return static_cast<uint32_t>(v);
    return fallback;
}

/**
 * 名字: LUNASERVER_SAFE_POS_FLUSH_MS
 * 默认: 调用方初值；合法 0..120000；作用: 安全坐标刷盘间隔；实验性: 否
 */
inline bool SafePosFlushMsFromEnv(int64_t *flush_ms) {
    const char *v = EnvRaw("LUNASERVER_SAFE_POS_FLUSH_MS");
    if (!v || !flush_ms)
        return false;
    const int n = std::atoi(v);
    if (n < 0 || n > 120000)
        return false;
    *flush_ms = n;
    return true;
}

/**
 * 名字: LUNASERVER_SAFE_POS_FLUSH_DIST
 * 默认: 4.f；合法 (0, 1000)；作用: 安全坐标刷盘距离阈值；实验性: 否
 */
inline bool SafePosFlushDistFromEnv(float *flush_dist) {
    const char *v = EnvRaw("LUNASERVER_SAFE_POS_FLUSH_DIST");
    if (!v || !flush_dist)
        return false;
    const float d = std::strtof(v, nullptr);
    if (!(d > 0.f && d < 1000.f))
        return false;
    *flush_dist = d;
    return true;
}

/** 名字: LUNASERVER_CHAT_MAX_CP；默认: 200；实验性: 否 */
inline int ChatMaxCodepoints() { return EnvBoundedInt("LUNASERVER_CHAT_MAX_CP", 200, 8, 2000); }
/** 名字: LUNASERVER_CHAT_MAX_BYTES；默认: 800；实验性: 否 */
inline int ChatMaxBytes() { return EnvBoundedInt("LUNASERVER_CHAT_MAX_BYTES", 800, 16, 4096); }
/** 名字: LUNASERVER_CHAT_PER_PLAYER；默认: 5；实验性: 否 */
inline int ChatPerPlayer() { return EnvBoundedInt("LUNASERVER_CHAT_PER_PLAYER", 5, 1, 60); }
/** 名字: LUNASERVER_CHAT_WINDOW_SEC；默认: 2；实验性: 否 */
inline int ChatWindowSec() { return EnvBoundedInt("LUNASERVER_CHAT_WINDOW_SEC", 2, 1, 60); }
/** 名字: LUNASERVER_NAME_QUERY_PER_PLAYER；默认: 8；实验性: 否 */
inline int NameQueryPerPlayer() {
    return EnvBoundedInt("LUNASERVER_NAME_QUERY_PER_PLAYER", 8, 1, 60);
}
/** 名字: LUNASERVER_NAME_QUERY_WINDOW_SEC；默认: 10；实验性: 否 */
inline int NameQueryWindowSec() {
    return EnvBoundedInt("LUNASERVER_NAME_QUERY_WINDOW_SEC", 10, 1, 120);
}
