#pragma once

/**
 * @file GatewayRpcChannels.h
 * @brief Gateway 下游 bRPC Channel 不可变快照中心（Auth/Session + GameLogic）。
 *
 * 设计要点：
 * - Init 构造新 `RpcChannelSnapshot` 后原子整份替换，读者无锁 acquire 读取；
 * - 空地址或 Init 失败保留上一份快照，避免服务发现瞬时抖动清空可用连接；
 * - 具体 RPC 调用已按业务边界拆分在 GatewayAuthClient / GatewaySessionClient /
 *   GatewaySceneClient / GatewayLogicClient 四个专用客户端中。
 */
#include "RpcChannelSnapshot.h"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace brpc {
class Channel;
}

/** Gateway 下游 bRPC Channel RCU 快照管理器单例。 */
class GatewayRpcChannels {
public:
    /** 获取进程级唯一单例。 */
    static GatewayRpcChannels &Instance();

    /**
     * 使用单个地址、逗号分隔地址串或 `list://...` URL 初始化 Auth/Session Channel。
     * @param session_addr_or_csv Session 服务地址串。
     * @param timeout_ms 单次 RPC 默认超时时间（毫秒）。
     */
    bool InitAuthSession(const std::string &session_addr_or_csv, int timeout_ms = 3000);

    /**
     * 使用多节点地址列表初始化 Auth/Session Channel，并原子发布新快照（保留现有 Logic Channel）。
     * 列表为空或 bRPC Channel 初始化失败时保留上一版快照。
     */
    bool InitAuthSession(const std::vector<std::string> &session_addrs, int timeout_ms = 3000);

    /** 当前快照中 Session 后端节点数量（用于幂等接口应用层多 peer 故障重试上限）。 */
    size_t session_peer_count() const;

    /**
     * 初始化/热更新 GameLogic Channel 映射表，并原子发布新快照（保留现有 Session Channel）。
     * 对相同 `logic_id + addr` 的既有 Channel 直接复用；任意节点初始化失败则整批放弃发布。
     */
    bool InitLogicChannels(const std::vector<std::string> &logic_addrs,
                           const std::vector<std::string> &logic_ids, int timeout_ms = 3000);

    /** Auth/Session Channel 是否已就绪（快照非空且 session channel 有效）。 */
    bool ready() const;

    /** 无锁 acquire 读取当前不可变 Channel 快照，调用方持有期间旧 Channel 不会被析构。 */
    std::shared_ptr<const RpcChannelSnapshot> CurrentSnapshot() const;

    /** 按 logic_instance_id 查找对应 Channel；空 ID 或未注册 ID 返回 nullptr（fail-closed）。 */
    std::shared_ptr<brpc::Channel> SharedLogicChannel(const std::string &id) const;

    /** 当前配置的默认 RPC 超时时间（毫秒）。 */
    int timeout_ms() const { return timeout_ms_.load(std::memory_order_relaxed); }

private:
    GatewayRpcChannels() = default;
    /** 递增版本号并 release 语义原子发布新快照。 */
    void Publish(std::shared_ptr<RpcChannelSnapshot> next);

    std::shared_ptr<const RpcChannelSnapshot> snap_{std::make_shared<RpcChannelSnapshot>()};
    std::atomic<uint64_t> version_{0};
    std::atomic<int> timeout_ms_{3000};
};
