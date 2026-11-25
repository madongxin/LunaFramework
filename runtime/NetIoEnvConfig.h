#pragma once

/**
 * @file NetIoEnvConfig.h
 * @brief 网络 IO / 帧 / 出口预算相关环境变量（阶段 3）
 */

#include "EnvConfig.h"

#include <cstdint>

/**
 * 名字: LUNASERVER_SENDBUF_V2
 * 默认: 关（首字符为 '1' 即开，不要求恰好单字符）；作用: 发送缓冲 V2；实验性: 是
 */
inline bool SendBufV2Enabled() {
    const char *env = EnvRaw("LUNASERVER_SENDBUF_V2");
    return env && env[0] == '1';
}

/**
 * 名字: LUNASERVER_READ_BACKPRESSURE
 * 默认: 关（首字符 '1'）；作用: 读侧反压；实验性: 是
 */
inline bool ReadBackpressureEnabled() {
    const char *env = EnvRaw("LUNASERVER_READ_BACKPRESSURE");
    return env && env[0] == '1';
}

/**
 * 名字: LUNASERVER_READ_WAKE_BYTES
 * 默认: 256*1024；下限 16*1024；作用: 读唤醒字节阈值；实验性: 否
 */
inline int ReadWakeBytesFromEnv() {
    const char *cap_env = EnvRaw("LUNASERVER_READ_WAKE_BYTES");
    int wake_cap = (cap_env && *cap_env) ? std::atoi(cap_env) : (256 * 1024);
    if (wake_cap < 16 * 1024)
        wake_cap = 16 * 1024;
    return wake_cap;
}

/**
 * 名字: LUNASERVER_CONNECT_RATE_MAX
 * 默认: 80；合法 1..100000；作用: 网关连接速率上限；实验性: 否
 */
inline uint32_t ConnectRateMaxFromEnv(uint32_t fallback = 80) {
    const char *e = EnvRaw("LUNASERVER_CONNECT_RATE_MAX");
    if (!e)
        return fallback;
    const int v = std::atoi(e);
    if (v > 0 && v <= 100000)
        return static_cast<uint32_t>(v);
    return fallback;
}

/**
 * 名字: LUNASERVER_MAP_LINE_SYNC_MS
 * 默认: 调用方默认（未设或 <500 不覆盖）；作用: 分线推送最小间隔；实验性: 否
 */
inline bool MapLineSyncMsFromEnv(int *out) {
    const char *env = EnvRaw("LUNASERVER_MAP_LINE_SYNC_MS");
    if (!env || !out)
        return false;
    const int v = std::atoi(env);
    if (v < 500)
        return false;
    *out = v;
    return true;
}

/**
 * 名字: LUNASERVER_MAX_FRAME_BYTES
 * 默认: 调用方 kMaxFrameSize；作用: Proto 单帧上限；实验性: 否
 */
inline const char *MaxFrameBytesEnvRaw() { return EnvRaw("LUNASERVER_MAX_FRAME_BYTES"); }

/**
 * 名字: LUNASERVER_EGRESS_BUDGET_MBPS
 * 默认: 2.4；下限 0.1；作用: 整机出口预算 Mbps（SharedClass 未设时）；实验性: 否
 */
inline double EgressBudgetMbpsFromEnv() {
    const char *env = EnvRaw("LUNASERVER_EGRESS_BUDGET_MBPS");
    double mbps = (env && *env) ? std::atof(env) : 2.4;
    if (mbps < 0.1)
        mbps = 0.1;
    return mbps;
}

/**
 * 名字: LUNASERVER_FORCE_NOT_READY
 * 默认: 关；作用: 健康检查强制 not-ready（演练）；实验性: 是
 */
inline bool ForceNotReadyFromEnv() {
    const char *v = EnvRaw("LUNASERVER_FORCE_NOT_READY");
    return v && (std::strcmp(v, "1") == 0 || std::strcmp(v, "true") == 0);
}

/**
 * 名字: LUNASERVER_ENABLE_ETCD_V2
 * 默认: 关（恰好 "1"）；作用: 启用遗留 etcd v2 发现；实验性: 是
 */
inline bool EtcdV2EnabledFromEnv() {
    const char *en = EnvRaw("LUNASERVER_ENABLE_ETCD_V2");
    return en && std::strcmp(en, "1") == 0;
}

/**
 * 名字: LUNASERVER_FORBID_MYSQL
 * 默认: 关；作用: 禁止本进程初始化 MySQL 连接池；实验性: 否（数据边界）
 */
inline bool ForbidMysqlFromEnv() {
    const char *v = EnvRaw("LUNASERVER_FORBID_MYSQL");
    return v && std::strcmp(v, "1") == 0;
}

/**
 * 名字: REDIS_CMD_TIMEOUT_MS
 * 默认: 500；合法 200..5000；作用: hiredis 单命令超时；实验性: 否
 */
inline long RedisCmdTimeoutMsFromEnv(long fallback = 500) {
    const char *e = EnvRaw("REDIS_CMD_TIMEOUT_MS");
    if (!e)
        return fallback;
    char *end = nullptr;
    const long parsed = std::strtol(e, &end, 10);
    if (end != e && parsed >= 200 && parsed <= 5000)
        return parsed;
    return fallback;
}
