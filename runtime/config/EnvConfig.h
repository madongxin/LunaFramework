#pragma once

/**
 * @file EnvConfig.h
 * @brief 环境变量读取公共辅助（各 *EnvConfig / MoveSendConfig 共用）
 *
 * MoveSendConfig 及其它 *EnvConfig / *Config 头复用本文件，避免各处重复实现
 * getenv 解析。名字与默认值语义以各业务 accessor 为准；本文件不引入新开关。
 */

#include <cstdlib>
#include <cstring>
#include <string>

/**
 * 有界整数：未设置/空串用 fallback，再 clamp 到 [min_v, max_v]。
 * 与历史 MoveEnvInt 行为一致。
 */
inline int EnvBoundedInt(const char *name, int fallback, int min_v, int max_v) {
    const char *env = std::getenv(name);
    int v = (env && *env) ? std::atoi(env) : fallback;
    if (v < min_v)
        v = min_v;
    if (v > max_v)
        v = max_v;
    return v;
}

/** 兼容旧名：与 EnvBoundedInt 相同。 */
inline int MoveEnvInt(const char *name, int fallback, int min_v, int max_v) {
    return EnvBoundedInt(name, fallback, min_v, max_v);
}

/**
 * 显式 opt-in：仅当值为恰好 "1"（单字符）时为真。
 * 未设置 / 空 / 其它值均为假。
 */
inline bool EnvFlagExact1(const char *name) {
    const char *env = std::getenv(name);
    return env && env[0] == '1' && env[1] == '\0';
}

/** AOI V2 历史别名：与 EnvFlagExact1 相同。 */
inline bool AoiV2Flag(const char *name) { return EnvFlagExact1(name); }

/**
 * 默认开：未设置或空视为开；显式恰好 "1" 为开；其它非空值关闭。
 */
inline bool EnvFlagDefaultOn(const char *name) {
    const char *env = std::getenv(name);
    if (!env || !*env)
        return true;
    return env[0] == '1' && env[1] == '\0';
}

/**
 * 真值判定：1 / true / TRUE / on（FormalMode / 管理口常用）。
 * 未设置或其它值均为假。
 */
inline bool EnvFlagTruthy(const char *name) {
    const char *v = std::getenv(name);
    return v && (std::strcmp(v, "1") == 0 || std::strcmp(v, "true") == 0 ||
                 std::strcmp(v, "TRUE") == 0 || std::strcmp(v, "on") == 0);
}

/** 原始 getenv；可能为 nullptr。 */
inline const char *EnvRaw(const char *name) { return std::getenv(name); }

/** 非空串指针；未设置或空串返回 nullptr。 */
inline const char *EnvNonEmpty(const char *name) {
    const char *e = std::getenv(name);
    return (e && *e) ? e : nullptr;
}
