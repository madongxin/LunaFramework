#pragma once

/**
 * @file FailpointEnvConfig.h
 * @brief 测试 failpoint 环境变量（正式环境勿设）
 *
 * 未设置时延迟是 0，提交后退出是关。这两个函数不读 LUNASERVER_FORMAL：
 * Formal 下同样是默认关，环境变量一旦设上仍会延迟或 _exit。
 * LUNASERVER_FAILPOINT_MUTATION_* 在 GameDbAssetStore.cpp，未设置则关，也不看 Formal。
 */

#include "EnvConfig.h"

/**
 * 名字: LUNASERVER_FAILPOINT_DELAY_MS
 * 默认: 未设置；作用: GameDB 提交后、响应前 usleep 延迟；实验性: 是（仅测试）
 */
inline int FailpointDelayMsFromEnv() {
    const char *delay = EnvRaw("LUNASERVER_FAILPOINT_DELAY_MS");
    if (!delay)
        return 0;
    const int ms = std::atoi(delay);
    return ms > 0 ? ms : 0;
}

/**
 * 名字: LUNASERVER_FAILPOINT_ABORT_AFTER_COMMIT
 * 默认: 关（首字符 '1'）；作用: 提交后 _exit(97)；实验性: 是（仅测试）
 */
inline bool FailpointAbortAfterCommitFromEnv() {
    const char *abort = EnvRaw("LUNASERVER_FAILPOINT_ABORT_AFTER_COMMIT");
    return abort && abort[0] == '1';
}
