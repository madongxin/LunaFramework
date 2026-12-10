#pragma once

/**
 * @file GatewayPushClient.h
 * @brief 按 gateway_instance_id 把 PushBatch 打到对应 Gateway。
 *
 * 实现放在本目录，也会链进 GameLogic 进程，不是只给 Gateway 进程用。
 */
#include "RpcChannelSnapshot.h"
#include "gateway_push.pb.h"

#include <atomic>
#include <memory>
#include <string>

namespace brpc {
class Channel;
}

/**
 * @brief Gateway Push 定向推送客户端单例（供 GameLogic / Session 进程按 `gateway_instance_id` 精确推送）。
 *
 * 架构不变量：
 * - PushBatch 与 KickConnection 严格按 `gateway_instance_id` 定向单台 Gateway，绝不做全网关广播；
 * - 内部维护不可变 `GatewayPushSnapshot`（RCU 原子替换），无锁读 Channel，在途 RPC 持有 `shared_ptr` 不悬空。
 */
class GatewayPushClient {
public:
    /** 获取进程级单例。 */
    static GatewayPushClient &Instance();

    /**
     * 静态注册或更新某 Gateway 的内部 Push bRPC 地址，并原子发布新 Channel 快照。
     * 拒绝 `0.0.0.0:` 通配监听地址；地址未变化时不重建 Channel；Init 失败保留上一版快照。
     */
    void SetGatewayPushAddr(const std::string &gateway_instance_id, const std::string &addr);

    /**
     * 确保目标 `gateway_instance_id` 已有可用 Channel：
     * 快路径命中快照直接返回 true；未命中时通过 `IServiceRegistry("gateway_push")` 动态发现并建立映射。
     */
    bool EnsureChannel(const std::string &gateway_instance_id);

    /**
     * 同步向指定 Gateway 发送批量推送请求（不广播）。
     * @return 传输层成功且 `rsp->ok()` 为 true 时返回 true；否则填充错误信息到 `rsp`。
     */
    bool PushBatch(const std::string &gateway_instance_id, const gwpush::PushBatchRequest &req,
                   gwpush::PushBatchResponse *rsp);

    /**
     * 异步向目标 Gateway 发起顶号/踢下线通知（fire-and-forget）。
     * 最佳努力：失败只记日志，不阻塞上游 Session CAS 流程。
     */
    void KickConnectionAsync(const std::string &gateway_instance_id, uint64_t player_id,
                             const std::string &session_id, uint64_t generation,
                             const std::string &reason);

    /** 当前 Channel 快照单调递增版本号（用于观测热更新是否生效）。 */
    uint64_t snapshot_version() const;

private:
    GatewayPushClient() = default;
    /** 无锁 acquire 读取当前不可变快照。 */
    std::shared_ptr<const GatewayPushSnapshot> Current() const;
    /** 递增版本号并 release 语义原子发布新快照。 */
    void Publish(std::shared_ptr<GatewayPushSnapshot> next);

    /** 当前生效的 Gateway -> Channel 不可变映射快照。 */
    std::shared_ptr<const GatewayPushSnapshot> snap_{std::make_shared<GatewayPushSnapshot>()};
    /** 单调递增的快照发布版本号。 */
    std::atomic<uint64_t> version_{0};
};
