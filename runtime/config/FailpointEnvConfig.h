#pragma once

/**
 * @file FailpointEnvConfig.h
 * @brief 测试 failpoint 环境变量（仅非正式环境生效）
 *
 * LUNASERVER_FORMAL=1 时强制 fail-closed 返回关闭，防止线上误配导致延迟或 _exit(97)。
 * 未设置时延迟是 0，提交后退出是关。
 */

#include "EnvConfig.h"
#include "FormalMode.h"

/**
 * 名字: LUNASERVER_FAILPOINT_DELAY_MS
 * 默认: 未设置；作用: GameDB 提交后、响应前 usleep 延迟；实验性: 是（仅非正式测试）
 */
inline int FailpointDelayMsFromEnv() {
    if (FormalModeEnabled())
        return 0;
    const char *delay = EnvRaw("LUNASERVER_FAILPOINT_DELAY_MS");
    if (!delay)
        return 0;
    const int ms = std::atoi(delay);
    return ms > 0 ? ms : 0;
}

/**
 * 名字: LUNASERVER_FAILPOINT_ABORT_AFTER_COMMIT
 * 默认: 关（首字符 '1'）；作用: 提交后 _exit(97)；实验性: 是（仅非正式测试）
 */
inline bool FailpointAbortAfterCommitFromEnv() {
    if (FormalModeEnabled())
        return false;
    const char *abort = EnvRaw("LUNASERVER_FAILPOINT_ABORT_AFTER_COMMIT");
    return abort && abort[0] == '1';
}
