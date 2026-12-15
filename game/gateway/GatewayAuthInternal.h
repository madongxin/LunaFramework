#pragma once

/**
 * @file GatewayAuthInternal.h
 * @brief GatewayLogin / GatewayReconnect 共享的内部异步投递辅助。
 */
#include "PlayerSerialQueue.h"
#include "RpcWorkerPool.h"

#include <cstdint>
#include <memory>
#include <utility>

namespace gateway {
namespace internal {

/**
 * @brief 将同步认证/重连任务安全投递到 RpcWorkerPool 快队列执行。
 *
 * 先在 PlayerSerialQueue 上调用 MarkAsyncInFlight 占住该 shard_key，避免同玩家的 Logout 或其他
 * 串行命令与本次登录/重连并发交错；若线程池投递失败则立即 ClearAsyncInFlight 释放槽位。
 */
template <typename Fn> bool LaunchRpcWork(uint64_t shard_key, Fn fn) {
    PlayerSerialQueue::Instance().MarkAsyncInFlight(shard_key);
    auto heap = std::make_shared<Fn>(std::move(fn));
    if (!RpcWorkerPool::Instance().TryPostFast([heap]() { (*heap)(); })) {
        PlayerSerialQueue::Instance().ClearAsyncInFlight(shard_key);
        return false;
    }
    return true;
}

}  // namespace internal
}  // namespace gateway
