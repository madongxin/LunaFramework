#pragma once

/**
 * @file MapLeaseKeeper.h
 * @brief 周期续租本机拥有的地图 lease，防止被其它 Logic 抢走
 *
 * 对 MapInstanceRegistry::ListOwned 的每张图调用 Session HeartbeatOwner；
 * 续租失败或本地 lease 已过期 → Release（fail-closed），避免双主写。
 *
 * 协作：由 GameLogic EventLoop 周期 Tick；lease_sec 应小于 Placement 侧 TTL 并留心跳裕量。
 */

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

/**
 * GameLogic 侧 Owner lease 续租器。
 * 续租失败或本地 lease 过期 → Release（fail-closed）。
 */
class MapLeaseKeeper {
public:
    static MapLeaseKeeper &Instance();

    /** 注入远程 Session 续租回调（解耦 runtime/map 与 SessionRpcClient）。 */
    using RemoteReadyFn = std::function<bool()>;
    using RemoteHeartbeatFn =
        std::function<bool(uint64_t, const std::string &, uint64_t, uint32_t, int64_t *)>;
    void SetRemoteHeartbeat(RemoteReadyFn ready_fn, RemoteHeartbeatFn heartbeat_fn);

    /** 期望租约时长（秒）；Tick 内传给 HeartbeatOwner。 */
    void SetLeaseSec(uint32_t sec);
    uint32_t lease_sec() const { return lease_sec_; }

    /** 由 EventLoop 周期调用：续租全部本地 Claim；失败则 Release。 */
    void Tick();

private:
    MapLeaseKeeper() = default;
    uint32_t lease_sec_ = 30;
    std::mutex remote_mu_;
    RemoteReadyFn remote_ready_;
    RemoteHeartbeatFn remote_heartbeat_;
};
