#pragma once

/**
 * @file LogEnvConfig.h
 * @brief 日志相关环境变量（阶段 3）
 *
 * 独立于 runtime/EnvConfig，避免 log 库反向依赖 runtime。
 */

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
