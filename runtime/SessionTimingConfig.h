#pragma once

/**
 * @file SessionTimingConfig.h
 * @brief 会话宽限 / Kick 通知等时间相关环境变量（阶段 3）
 */

#include "EnvConfig.h"

/**
 * 名字: LUNASERVER_SESSION_GRACE_SEC
 * 默认: 45（调用方初值）；合法 1..3600；作用: GameLogic 断线宽限秒数；实验性: 否
 * @return 解析成功则覆盖 *grace_sec
 */
inline bool SessionGraceSecFromEnv(int *grace_sec) {
    const char *env = EnvRaw("LUNASERVER_SESSION_GRACE_SEC");
    if (!env || !grace_sec)
        return false;
    const int v = std::atoi(env);
    if (v < 1 || v > 3600)
        return false;
    *grace_sec = v;
    return true;
}

/**
 * 名字: LUNASERVER_SESSION_REPLACE_GRACE_SEC
 * 默认: 3.0；合法 0..30；作用: 顶号/替换后 Kick 通知宽限（秒）；实验性: 否
 * 优先于 LUNASERVER_KICK_NOTIFY_GRACE_MS。
 */
inline bool SessionReplaceGraceSecFromEnv(double *grace) {
    const char *e = EnvRaw("LUNASERVER_SESSION_REPLACE_GRACE_SEC");
    if (!e || !grace)
        return false;
    char *end = nullptr;
    const double sec = std::strtod(e, &end);
    if (end == e || sec < 0.0 || sec > 30.0)
        return false;
    *grace = sec;
    return true;
}

/**
 * 名字: LUNASERVER_KICK_NOTIFY_GRACE_MS
 * 默认: 无（仅当 REPLACE_GRACE_SEC 未设置时回退）；合法 <=30000
 * 作用: 旧版 Kick 宽限毫秒；实验性: 否（兼容）
 */
inline bool KickNotifyGraceMsFromEnv(double *grace_sec) {
    const char *ms_env = EnvRaw("LUNASERVER_KICK_NOTIFY_GRACE_MS");
    if (!ms_env || !grace_sec)
        return false;
    char *end = nullptr;
    const unsigned long ms = std::strtoul(ms_env, &end, 10);
    if (end == ms_env || ms > 30000)
        return false;
    *grace_sec = static_cast<double>(ms) / 1000.0;
    return true;
}
