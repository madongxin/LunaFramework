#pragma once

/**
 * @file GatewayAuthInternal.h
 * @brief GatewayLogin / GatewayReconnect / GatewayLogout 共享的内部辅助：
 *        1) EncodeGatewayAuthResponse：公共错误码提升 + 长度前缀封帧；
 *        2) LaunchRpcWork：占住玩家串行槽后投递至 RpcWorkerPool 快队列。
 */
#include "PlayerSerialQueue.h"
#include "ProtoFraming.h"
#include "PublicError.h"
#include "RpcWorkerPool.h"
#include "game.pb.h"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace gameproto {

/**
 * @brief 统一提升公共错误码并将 GameResponse 序列化为带长度前缀的 TCP 协议帧。
 *
 * PromotePublicError 会补齐外层 error_code/ok 语义并统计错误码指标，确保客户端收到一致的错误格式。
 */
inline bool EncodeGatewayAuthResponse(game::GameResponse &rsp, std::string *frame,
                                      uint64_t conn_id = 0) {
    gameproto::PromotePublicError(&rsp, conn_id);
    std::string body;
    if (!rsp.SerializeToString(&body))
        return false;
    return EncodeFrame(body, frame);
}

}  // namespace gameproto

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
