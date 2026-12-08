#pragma once

/**
 * @file LogEnvConfig.h
 * @brief 日志相关环境变量（格式、轮转体积、保留份数与天数）
 *
 * 独立于 runtime/EnvConfig，避免 log 库反向依赖 runtime。
 */

#include <cstdint>
#include <cstdlib>

/**
 * 名字: LUNASERVER_LOG_JSON
 * 默认: 跟随 LUNASERVER_FORMAL 首字符是否为 '1'
 * 作用: 显式 0 关 / 显式 1 开 JSON 日志；实验性: 否
 */
inline bool JsonLogsEnabledFromEnv() {
    const char *flag = std::getenv("LUNASERVER_LOG_JSON");
    if (flag && flag[0] == '0')
        return false;
    if (flag && flag[0] == '1')
        return true;
    const char *formal = std::getenv("LUNASERVER_FORMAL");
    return formal && formal[0] == '1';
}

/**
 * 名字: LUNASERVER_LOG_STDERR
 * 默认: 非 Formal 为开（1），Formal（LUNASERVER_FORMAL=1）默认关（0），避免业务线程同步写 stderr 阻塞
 * 作用: 控制 AsyncLogging::Append 是否同步回显到 stderr；实验性: 否
 */
inline bool StderrEchoEnabledFromEnv() {
    const char *flag = std::getenv("LUNASERVER_LOG_STDERR");
    if (flag && flag[0] == '0')
        return false;
    if (flag && flag[0] == '1')
        return true;
    const char *formal = std::getenv("LUNASERVER_FORMAL");
    return !(formal && formal[0] == '1');
}

/**
 * 名字: LUNASERVER_LOG_MAX_FILE_MB
 * 默认: 128 MiB（范围 1..2048）
 * 作用: 单日志文件滚动阈值（MB）；达到后重命名归档并清理历史日志；实验性: 否
 */
inline int64_t LogMaxFileBytesFromEnv() {
    int mb = 128;
    if (const char *v = std::getenv("LUNASERVER_LOG_MAX_FILE_MB")) {
        if (*v) {
            const int parsed = std::atoi(v);
            if (parsed >= 1 && parsed <= 2048)
                mb = parsed;
        }
    }
    return static_cast<int64_t>(mb) * 1024 * 1024;
}

/**
 * 名字: LUNASERVER_LOG_MAX_FILES
 * 默认: 14 份（范围 0..1000；0 表示不按份数清理）
 * 作用: 每个日志前缀最多保留的归档文件数；实验性: 否
 */
inline int LogMaxBackupFilesFromEnv() {
    if (const char *v = std::getenv("LUNASERVER_LOG_MAX_FILES")) {
        if (*v) {
            const int parsed = std::atoi(v);
            if (parsed >= 0 && parsed <= 1000)
                return parsed;
        }
    }
    return 14;
}

/**
 * 名字: LUNASERVER_LOG_MAX_AGE_DAYS
 * 默认: 14 天（范围 0..3650；0 表示不按天数清理）
 * 作用: 归档日志文件最长保留天数；实验性: 否
 */
inline int LogMaxAgeDaysFromEnv() {
    if (const char *v = std::getenv("LUNASERVER_LOG_MAX_AGE_DAYS")) {
        if (*v) {
            const int parsed = std::atoi(v);
            if (parsed >= 0 && parsed <= 3650)
                return parsed;
        }
    }
    return 14;
}
