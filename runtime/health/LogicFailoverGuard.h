#pragma once

/**
 * @file LogicFailoverGuard.h
 * @brief GameLogic 突然宕机快速熔断、隔离与故障切换守卫
 *
 * 当某台 GameLogic 进程异常崩溃（kill -9 / OOM / 断网）时：
 *   1. 连续 RPC 传输失败达到阈值（默认 3 次）即刻将该 instance_id 隔离 quarantine_ms（默认 5s），
 *      后续请求快速失败返回 ERR_LOGIC_UNAVAILABLE，避免数百名玩家阻塞 3s 超时造成网关雪崩。
 *   2. 触发防风暴冷却保护的异步服务发现刷新回调（同一冷却窗口内仅触发一次刷新）。
 *   3. 提供 PickHealthyFallback 避开所有隔离实例选择健康替代节点；节点恢复后首次成功自动解除隔离。
 */

#include <cstdint>
#include <functional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

struct LogicFailoverReport {
    bool quarantined = false;
    bool newly_quarantined = false;
    bool triggered_refresh = false;
    uint32_t consecutive_failures = 0;
};

struct LogicInstanceHealth {
    std::string instance_id;
    uint32_t consecutive_failures = 0;
    uint64_t total_failures = 0;
    int32_t last_error_code = 0;
    int64_t last_failure_ms = 0;
    int64_t quarantined_until_ms = 0;
    bool quarantined = false;
};

class LogicFailoverGuard {
public:
    using RefreshCallback = std::function<void(const std::string &dead_instance_id)>;

    static LogicFailoverGuard &Instance();

    void Configure(uint32_t failure_threshold, int64_t quarantine_ms, int64_t refresh_cooldown_ms);
    void SetOnQuarantineRefreshFn(RefreshCallback cb);

    /** 记录一次针对 instance_id 的 RPC 传输失败（连接拒绝/断开/超时等）。 */
    LogicFailoverReport ReportRpcFailure(const std::string &instance_id, int32_t error_code,
                                         int64_t now_ms = 0);

    /** 记录一次 RPC 成功：清零连续失败计数并立刻解除隔离。 */
    void ReportRpcSuccess(const std::string &instance_id);

    /** 快速判断该 GameLogic 实例当前是否处于熔断隔离窗口内。 */
    bool IsQuarantined(const std::string &instance_id, int64_t now_ms = 0) const;

    /** 从候选列表中挑选非 dead 且未隔离的健康 GameLogic 节点。 */
    std::string PickHealthyFallback(const std::string &dead_instance_id,
                                    const std::vector<std::string> &candidates,
                                    int64_t now_ms = 0) const;

    /** 导出所有记录过的 GameLogic 健康与熔断状态（供 /api/admin/logic_health）。 */
    std::vector<LogicInstanceHealth> Snapshot(int64_t now_ms = 0) const;

    void ResetForTest();

private:
    LogicFailoverGuard() = default;
    static int64_t NowMs();

    struct Entry {
        uint32_t consecutive_failures = 0;
        uint64_t total_failures = 0;
        int32_t last_error_code = 0;
        int64_t last_failure_ms = 0;
        int64_t quarantined_until_ms = 0;
    };

    mutable std::shared_mutex mu_;
    uint32_t failure_threshold_ = 3;
    int64_t quarantine_ms_ = 5000;
    int64_t refresh_cooldown_ms_ = 1000;
    int64_t last_refresh_ms_ = 0;
    RefreshCallback on_refresh_;
    std::unordered_map<std::string, Entry> states_;
};
