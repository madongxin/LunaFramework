#pragma once

/**
 * @file FriendEnvConfig.h
 * @brief 好友/黑名单/在线状态推送环境变量
 *
 * 位于 runtime/，供 game 与 db 共用，避免 db→game 反向依赖。
 */

#include "EnvConfig.h"

/**
 * 名字: LUNASERVER_FRIEND_MAX_COUNT
 * 默认: 100；<=0 回退 100；作用: 好友列表分页/上限；实验性: 否
 */
inline int FriendMaxCountFromEnv() {
    const char *e = EnvRaw("LUNASERVER_FRIEND_MAX_COUNT");
    int v = (e && *e) ? std::atoi(e) : 100;
    if (v <= 0)
        v = 100;
    return v;
}

/**
 * 名字: LUNASERVER_FRIEND_BLOCK_MAX_COUNT
 * 默认: 100；合法 1..500；作用: 黑名单分页上限；实验性: 否
 * 注意: 文档中的 LUNASERVER_FRIEND_BLOCK_MAX 从未被代码读取（见 REFACTOR_NOTES）。
 */
inline int FriendBlockMaxCountFromEnv(int fallback = 100) {
    const char *e = EnvRaw("LUNASERVER_FRIEND_BLOCK_MAX_COUNT");
    if (!e)
        return fallback;
    const int v = std::atoi(e);
    if (v > 0 && v <= 500)
        return v;
    return fallback;
}

/** 名字: LUNASERVER_FRIEND_PRESENCE_BATCH_MAX；默认: 200；实验性: 否 */
inline int FriendPresenceBatchMax() {
    return EnvBoundedInt("LUNASERVER_FRIEND_PRESENCE_BATCH_MAX", 200, 1, 1000);
}
/** 名字: LUNASERVER_FRIEND_PRESENCE_QUEUE_MAX；默认: 4096；实验性: 否 */
inline int FriendPresenceQueueMax() {
    return EnvBoundedInt("LUNASERVER_FRIEND_PRESENCE_QUEUE_MAX", 4096, 1, 100000);
}
/** 名字: LUNASERVER_FRIEND_PRESENCE_WINDOW_MS；默认: 400；实验性: 否 */
inline int FriendPresenceWindowMs() {
    return EnvBoundedInt("LUNASERVER_FRIEND_PRESENCE_WINDOW_MS", 400, 50, 5000);
}

/**
 * 好友申请频率：未设置或非法（<=0）回退默认。
 * 名字: LUNASERVER_FRIEND_RATE_PER_MINUTE / HOUR / DAY
 * 默认: 10 / 50 / 200；实验性: 否
 */
inline int FriendRatePositiveOrDefault(const char *name, int def) {
    const char *e = EnvRaw(name);
    if (!e || !*e)
        return def;
    const int v = std::atoi(e);
    return v > 0 ? v : def;
}
inline int FriendRatePerMinute() {
    return FriendRatePositiveOrDefault("LUNASERVER_FRIEND_RATE_PER_MINUTE", 10);
}
inline int FriendRatePerHour() {
    return FriendRatePositiveOrDefault("LUNASERVER_FRIEND_RATE_PER_HOUR", 50);
}
inline int FriendRatePerDay() {
    return FriendRatePositiveOrDefault("LUNASERVER_FRIEND_RATE_PER_DAY", 200);
}

/** FriendStore 历史 EnvInt：非法数字回退 def，合法值再 clamp。 */
inline int FriendStoreEnvInt(const char *k, int def, int lo, int hi) {
    const char *e = EnvRaw(k);
    if (!e || !*e)
        return def;
    char *end = nullptr;
    const long v = std::strtol(e, &end, 10);
    if (end == e)
        return def;
    if (v < lo)
        return lo;
    if (v > hi)
        return hi;
    return static_cast<int>(v);
}

/**
 * FriendStore 侧有界上限。
 * 名字: LUNASERVER_FRIEND_MAX_COUNT；默认: 100；范围 1..500；实验性: 否
 */
inline int FriendStoreMaxCount() {
    return FriendStoreEnvInt("LUNASERVER_FRIEND_MAX_COUNT", 100, 1, 500);
}
/**
 * 名字: LUNASERVER_FRIEND_BLOCK_MAX_COUNT；默认: 100；范围 1..500；实验性: 否
 */
inline int FriendStoreBlockMaxCount() {
    return FriendStoreEnvInt("LUNASERVER_FRIEND_BLOCK_MAX_COUNT", 100, 1, 500);
}
/**
 * 名字: LUNASERVER_FRIEND_REQUEST_MAX_PENDING；默认: 50；范围 1..200；实验性: 否
 */
inline int FriendRequestMaxPending() {
    return FriendStoreEnvInt("LUNASERVER_FRIEND_REQUEST_MAX_PENDING", 50, 1, 200);
}
/**
 * 名字: LUNASERVER_FRIEND_REQUEST_EXPIRE_DAYS；默认: 7；范围 1..90；实验性: 否
 */
inline int FriendRequestExpireDays() {
    return FriendStoreEnvInt("LUNASERVER_FRIEND_REQUEST_EXPIRE_DAYS", 7, 1, 90);
}
