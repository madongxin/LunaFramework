#pragma once

/**
 * @file NodeDrainController.h
 * @brief 节点平滑排空状态机（Idle -> Draining -> Drained），支持滚动升级零丢状态
 *
 * 相比固定 sleep(drain_sec)：
 *   1. 触发排空时立即将 ServiceHealth 置为 draining/not-ready（LB 摘流）并执行角色排空钩子
 *      （如 Gateway 停 accept、GameLogic 刷安全点与标记地图 draining）。
 *   2. WaitUntilDrained 轮询活跃连接/在线玩家数，归零即提前结束，超时按上限安全退出。
 *   3. 支持通过管理口 POST /api/admin/drain 提前排空、GET /api/admin/drain 观测进度。
 */

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

enum class NodeDrainState {
    Idle = 0,
    Draining = 1,
    Drained = 2,
};

struct NodeDrainSnapshot {
    NodeDrainState state = NodeDrainState::Idle;
    std::string reason;
    int64_t started_unix_ms = 0;
    int64_t deadline_unix_ms = 0;
    size_t active_count = 0;
    bool drained = false;
};

class NodeDrainController {
public:
    using ActiveCountFn = std::function<size_t()>;
    using OnDrainStartFn = std::function<void(const std::string &reason)>;

    static NodeDrainController &Instance();

    /** 注册活跃连接/在线玩家探针。 */
    void SetActiveCountFn(ActiveCountFn fn);

    /** 注册开始排空时的一次性通知钩子（如停 accept / 刷安全点）。 */
    void SetOnDrainStartFn(OnDrainStartFn fn);

    /** 进入 Draining 状态并设置最大排空窗口（秒）。幂等：若已在 Draining 仅按需收紧超时。 */
    void BeginDrain(const std::string &reason, int timeout_sec = 30);

    /** 取消人工排空，恢复 Idle 与 ServiceHealth 就绪态。 */
    bool CancelDrain();

    /**
     * 阻塞等待活跃数归零或到达 deadline。
     * @return true 表示活跃数已归零（Drained），false 表示超时退出。
     */
    bool WaitUntilDrained(int poll_ms = 100);

    NodeDrainSnapshot Snapshot() const;
    static const char *StateName(NodeDrainState st);

    void ResetForTest();

private:
    NodeDrainController() = default;

    mutable std::mutex mu_;
    NodeDrainState state_ = NodeDrainState::Idle;
    std::string reason_;
    int64_t started_unix_ms_ = 0;
    int64_t deadline_unix_ms_ = 0;
    ActiveCountFn active_count_fn_;
    OnDrainStartFn on_drain_start_fn_;
};
