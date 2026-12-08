#pragma once

/**
 * @file BootstrapEnvConfig.h
 * @brief 启动/周期任务/管理 HTTP 相关环境变量
 */

#include "EnvConfig.h"

#include <string>

/**
 * 名字: LUNASERVER_HTTP_BIND
 * 默认: 127.0.0.1；作用: 管理 HTTP 监听地址；实验性: 否
 */
inline std::string HttpBindFromEnv() {
    const char *http_bind_env = EnvRaw("LUNASERVER_HTTP_BIND");
    return (http_bind_env && *http_bind_env) ? http_bind_env : "127.0.0.1";
}

/**
 * 名字: LUNASERVER_HTTP_IO_THREADS
 * 默认: 调用方默认；合法 1..64；作用: 管理 HTTP IO 线程数；实验性: 否
 */
inline bool HttpIoThreadsFromEnv(int *out) {
    const char *e = EnvRaw("LUNASERVER_HTTP_IO_THREADS");
    if (!e || !out)
        return false;
    const int v = std::atoi(e);
    if (v < 1 || v > 64)
        return false;
    *out = v;
    return true;
}

/**
 * 名字: LUNASERVER_DRAIN_SEC
 * 默认: 调用方默认；合法 0..60；作用: 优雅退出排空秒数；实验性: 否
 */
inline bool DrainSecFromEnv(int *drain_sec) {
    const char *e = EnvRaw("LUNASERVER_DRAIN_SEC");
    if (!e || !drain_sec)
        return false;
    const int v = std::atoi(e);
    if (v < 0 || v > 60)
        return false;
    *drain_sec = v;
    return true;
}

/**
 * 名字: LUNASERVER_DISCOVERY_POLL_SEC
 * 默认: 5.0；<1.0 回退 5.0；作用: 服务发现轮询间隔；实验性: 否
 */
inline double DiscoveryPollSecFromEnv() {
    const char *poll_env = EnvRaw("LUNASERVER_DISCOVERY_POLL_SEC");
    double poll_sec = poll_env && *poll_env ? std::atof(poll_env) : 5.0;
    if (poll_sec < 1.0)
        poll_sec = 5.0;
    return poll_sec;
}

/**
 * 名字: LUNASERVER_SESSION_SWEEP
 * 默认: 未设置则按 role/instance 推断；作用: 强制 Session 清扫 leader；实验性: 否
 * 真值: 首字符 1/y/Y
 */
inline bool SessionSweepForceFromEnv(bool *forced_value) {
    const char *force = EnvRaw("LUNASERVER_SESSION_SWEEP");
    if (!force || !forced_value)
        return false;
    *forced_value = (force[0] == '1' || force[0] == 'y' || force[0] == 'Y');
    return true;
}

/**
 * 名字: LUNASERVER_PLACEMENT_IDLE_IV
 * 默认: 5.0；<=0.5 回退 5.0；作用: Placement idle 扫描间隔秒；实验性: 否
 */
inline double PlacementIdleIntervalSec() {
    const char *raw = EnvRaw("LUNASERVER_PLACEMENT_IDLE_IV");
    const double idle_iv = (raw != nullptr) ? std::atof(raw) : 5.0;
    return idle_iv > 0.5 ? idle_iv : 5.0;
}

/**
 * 名字: LUNASERVER_PLACEMENT_RECOVER_IV
 * 默认: 5.0；<=0.5 回退 5.0；作用: Placement 恢复调度间隔秒；实验性: 否
 */
inline double PlacementRecoverIntervalSec() {
    const char *raw = EnvRaw("LUNASERVER_PLACEMENT_RECOVER_IV");
    const double recover_iv = (raw != nullptr) ? std::atof(raw) : 5.0;
    return recover_iv > 0.5 ? recover_iv : 5.0;
}

/**
 * 名字: LUNASERVER_PLACEMENT_SCAN_COUNT
 * 默认: 不覆盖；>0 才生效；作用: Placement 扫描批量；实验性: 否
 */
inline bool PlacementScanCountFromEnv(size_t *out) {
    const char *sc = EnvRaw("LUNASERVER_PLACEMENT_SCAN_COUNT");
    if (!sc || !out)
        return false;
    const int n = std::atoi(sc);
    if (n <= 0)
        return false;
    *out = static_cast<size_t>(n);
    return true;
}

/**
 * 名字: LUNASERVER_ENABLE_ASAN_CRASH
 * 默认: 关（恰好 "1"）；作用: 管理口允许触发 ASan 崩溃；实验性: 是（仅调试）
 */
inline bool EnableAsanCrashFromEnv() {
    const char *asan = EnvRaw("LUNASERVER_ENABLE_ASAN_CRASH");
    return asan && std::strcmp(asan, "1") == 0;
}

/**
 * 名字: LUNASERVER_SCHEMA_CHECK
 * 默认: Formal 下若表存在则强校验，未建表则告警；显式 "1" 为强制 fail-closed，显式 "0" 跳过
 * 作用: 控制 gamedb/all 启动时的 MySQL schema_migrations 版本与校验和门禁；实验性: 否
 */
inline int SchemaCheckModeFromEnv() {
    const char *v = EnvRaw("LUNASERVER_SCHEMA_CHECK");
    if (!v || !*v)
        return -1;  // auto
    if (v[0] == '0' || v[0] == 'n' || v[0] == 'N')
        return 0;  // disabled
    if (v[0] == '1' || v[0] == 'y' || v[0] == 'Y')
        return 1;  // strict fail-closed
    return -1;
}

/**
 * 名字: LUNASERVER_MIGRATIONS_DIR
 * 默认: 空（由调用方解析 config/migrations）；作用: 覆盖迁移 SQL 目录；实验性: 否
 */
inline std::string MigrationsDirFromEnv() {
    const char *v = EnvRaw("LUNASERVER_MIGRATIONS_DIR");
    return (v && *v) ? std::string(v) : std::string();
}
