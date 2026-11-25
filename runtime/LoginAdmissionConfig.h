#pragma once

/**
 * @file LoginAdmissionConfig.h
 * @brief 登录准入 inflight 预算环境变量（阶段 3）
 *
 * 历史语义：未设置用 fallback，不做 lo/hi clamp（与 LoginAdmission.cpp 原 EnvInt 一致）；
 * 调用方再做业务侧裁剪。
 */

#include "EnvConfig.h"

/** 未设置/空串 → fallback；不做范围裁剪。 */
inline int LoginAdmissionEnvInt(const char *key, int fallback) {
    const char *v = EnvRaw(key);
    if (!v || !*v)
        return fallback;
    return std::atoi(v);
}

/**
 * 名字: LUNASERVER_LOGIN_INFLIGHT_MAX
 * 默认: 256；作用: 登录编排外层 inflight 上限；实验性: 否
 */
inline int LoginInflightMax() { return LoginAdmissionEnvInt("LUNASERVER_LOGIN_INFLIGHT_MAX", 256); }
/**
 * 名字: LUNASERVER_LOGIN_RECONNECT_RESERVE
 * 默认: 32；作用: 预留给重连的尾部名额；实验性: 否
 */
inline int LoginReconnectReserve() {
    return LoginAdmissionEnvInt("LUNASERVER_LOGIN_RECONNECT_RESERVE", 32);
}
/** 名字: LUNASERVER_LOGIN_AUTH_INFLIGHT；默认: base；实验性: 否 */
inline int LoginAuthInflight(int base) {
    return LoginAdmissionEnvInt("LUNASERVER_LOGIN_AUTH_INFLIGHT", base);
}
/** 名字: LUNASERVER_LOGIN_SESSION_INFLIGHT；默认: auth 上限；实验性: 否 */
inline int LoginSessionInflight(int fallback) {
    return LoginAdmissionEnvInt("LUNASERVER_LOGIN_SESSION_INFLIGHT", fallback);
}
/** 名字: LUNASERVER_LOGIN_BIND_INFLIGHT；默认: auth 上限；实验性: 否 */
inline int LoginBindInflight(int fallback) {
    return LoginAdmissionEnvInt("LUNASERVER_LOGIN_BIND_INFLIGHT", fallback);
}
/** 名字: LUNASERVER_LOGIN_ENTER_INFLIGHT；默认: auth 上限；实验性: 否 */
inline int LoginEnterInflight(int fallback) {
    return LoginAdmissionEnvInt("LUNASERVER_LOGIN_ENTER_INFLIGHT", fallback);
}
