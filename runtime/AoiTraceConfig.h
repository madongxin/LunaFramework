#pragma once

/**
 * @file AoiTraceConfig.h
 * @brief AOI 证据/追踪采样环境变量（阶段 3）
 */

#include "EnvConfig.h"

#include <cstdint>

/**
 * 名字: LUNASERVER_AOI_TRACE
 * 默认: 关（恰好 "1" 才开）；作用: 打开 AOI 追踪环形缓冲；实验性: 是（诊断）
 */
inline bool AoiTraceEnabledFromEnv() { return EnvFlagExact1("LUNASERVER_AOI_TRACE"); }

/**
 * 名字: LUNASERVER_AOI_TRACE_CAP
 * 默认: 由调用方传入的 kTraceCapDefault；合法范围 [16, kTraceCapMax]
 * 作用: 追踪环容量；实验性: 是
 * @return true 且写出 *out 表示环境变量提供了合法覆盖
 */
inline bool AoiTraceCapFromEnv(uint32_t lo, uint32_t hi, uint32_t *out) {
    const char *c = EnvRaw("LUNASERVER_AOI_TRACE_CAP");
    if (!c || !*c || !out)
        return false;
    const long v = std::strtol(c, nullptr, 10);
    if (v < static_cast<long>(lo) || v > static_cast<long>(hi))
        return false;
    *out = static_cast<uint32_t>(v);
    return true;
}

/**
 * 名字: LUNASERVER_AOI_TRACE_SAMPLE
 * 默认: 1；合法 1..10000；作用: 采样间隔；实验性: 是
 */
inline bool AoiTraceSampleFromEnv(int *out) {
    const char *s = EnvRaw("LUNASERVER_AOI_TRACE_SAMPLE");
    if (!s || !*s || !out)
        return false;
    const long v = std::strtol(s, nullptr, 10);
    if (v < 1 || v > 10000)
        return false;
    *out = static_cast<int>(v);
    return true;
}

/**
 * 名字: LUNASERVER_AOI_TRACE_MAX_VIEWERS
 * 默认: 0（不限制）；合法 1..10000；作用: 追踪观察者上限；实验性: 是
 */
inline bool AoiTraceMaxViewersFromEnv(int *out) {
    const char *n = EnvRaw("LUNASERVER_AOI_TRACE_MAX_VIEWERS");
    if (!n || !*n || !out)
        return false;
    const long v = std::strtol(n, nullptr, 10);
    if (v <= 0 || v > 10000)
        return false;
    *out = static_cast<int>(v);
    return true;
}
