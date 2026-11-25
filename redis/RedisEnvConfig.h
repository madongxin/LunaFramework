#pragma once

/**
 * @file RedisEnvConfig.h
 * @brief Redis 客户端相关环境变量（避免 redis → runtime 反向依赖）
 */

#include <cstdlib>

/**
 * 名字: REDIS_CMD_TIMEOUT_MS
 * 默认: 500；合法 200..5000；作用: hiredis 单命令超时；实验性: 否
 */
inline long RedisCmdTimeoutMsFromEnv(long fallback = 500) {
    const char *e = std::getenv("REDIS_CMD_TIMEOUT_MS");
    if (!e)
        return fallback;
    char *end = nullptr;
    const long parsed = std::strtol(e, &end, 10);
    if (end != e && parsed >= 200 && parsed <= 5000)
        return parsed;
    return fallback;
}
