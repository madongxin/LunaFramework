#pragma once

/**
 * @file PlayerSerialQueue.h
 * @brief 按 player_id 分片的串行队列：同玩家请求不并行
 *
 * InProcessTransport 投递目标；Start(shard_count) 后 Post 任务到对应分片线程。
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

/**
 * 按 player_id 分片的串行队列：同一 player 严格有序，不同 player 可并行。
 * 有界：分片深度 + 全局待处理上限；满则 TryPost 失败（调用方返回过载）。
 * 异步下游：MarkAsyncInFlight 后同玩家后续任务进入 deferred，直到 ClearAsyncInFlight。
 * 预排队防护：Worker 取 External 任务时若该玩家已 async_depth>0，改入 deferred。
 *
 * 生命周期：RUNNING → DRAINING → STOPPED
 * - DRAINING：拒绝新外部任务；已开始的 async completion 仍可入队
 * - STOPPED：不得 inline 执行会改玩家状态的 completion（Complete 返回 false）
 */
class PlayerSerialQueue {
public:
    enum class LifeState : uint8_t {
        kStopped = 0,
        kRunning = 1,
        kDraining = 2,
    };

    enum class StopResult : uint8_t {
        kDrained = 0,
        kCancelled = 1,
        kTimedOut = 2,
    };

    static PlayerSerialQueue &Instance();
    /** 按 map_instance_id 分片的独立邮箱（与玩家队列隔离） */
    static PlayerSerialQueue &MapMailbox();

    /** shard_count<=0 时按硬件并发估算 */
    void Start(int shard_count = 0);

    /**
     * 进入 DRAINING：拒绝新 TryPost，等待队列/async 排空或超时。
     * 超时仅记录；真正停线程由 Stop() 完成。
     */
    void BeginDrain(std::chrono::milliseconds deadline = std::chrono::milliseconds(3000));

    /**
     * 拒绝新任务、取消尚未开始的任务、协作取消在飞任务后 join worker。
     * 禁止 detach。任务必须轮询 stop_requested()。
     */
    StopResult Stop(std::chrono::milliseconds deadline = std::chrono::milliseconds(3000));

    bool stop_requested() const { return stop_requested_.load(std::memory_order_acquire); }

    bool started() const {
        const auto s = life_.load(std::memory_order_acquire);
        return s == LifeState::kRunning || s == LifeState::kDraining;
    }
    LifeState life_state() const { return life_.load(std::memory_order_acquire); }

    void SetLimits(size_t max_per_shard, size_t max_global);

    /**
     * 投递成功返回 true；队列满或非 RUNNING 返回 false（不 inline 执行）。
     * ignore_global_cap：断线 Unbind 不受全局和分片深度限制，避免 LEAVE 被丢掉。
     */
    bool TryPost(uint64_t player_id, std::function<void()> task, bool ignore_global_cap = false);

    /** 兼容旧路径：满时丢弃并打日志（Gateway 编排应改用 TryPost） */
    void Post(uint64_t player_id, std::function<void()> task);

    /**
     * 在任务内调用：标记该玩家进入一段异步（depth++），释放 shard worker；
     * 同玩家后续 TryPost / 已预排队 External 进入 deferred，保证有序。
     */
    void MarkAsyncInFlight(uint64_t player_id);

    /** 异步链结束：depth--；归零时将 deferred 拼回主队列 */
    void ClearAsyncInFlight(uint64_t player_id);

    /**
     * 异步完成投递：completion 插到队首；depth 在 completion 执行后再减一。
     * 若 completion 内再次 MarkAsyncInFlight（链式异步），deferred 不会被提前释放。
     * RUNNING/DRAINING：入队并返回 true（不受外部 max_global 限制）。
     * STOPPED：不执行 completion，返回 false（调用方应取消 done，勿改玩家状态）。
     */
    bool CompleteAsyncInFlight(uint64_t player_id, std::function<void()> completion);

    bool IsAsyncInFlight(uint64_t player_id) const;

    size_t pending_global() const { return pending_global_.load(std::memory_order_relaxed); }

    /** 该 key 所在分片主队列长度。Move 积压时用来立刻拒绝，而不是排队等到客户端超时。 */
    size_t QueuedOnShard(uint64_t key) const;

    // 仅供测试使用
    /** 测试用：等待所有分片队列变空且无在飞任务 */
    void DrainForTest();

private:
    PlayerSerialQueue() = default;
    ~PlayerSerialQueue();

    enum class TaskKind : uint8_t {
        kExternal = 0,
        kAsyncCompletion = 1,
    };

    struct TaskEntry {
        uint64_t player_id = 0;
        uint64_t submit_seq = 0;
        TaskKind kind = TaskKind::kExternal;
        std::function<void()> fn;
    };

    struct Shard {
        unsigned index = 0;
        std::mutex mu;
        std::condition_variable cv;
        std::deque<TaskEntry> q;
        std::unordered_map<uint64_t, std::deque<TaskEntry>> deferred;
        /** 同玩家异步嵌套深度；>0 时 External 进 deferred */
        std::unordered_map<uint64_t, int> async_depth;
        /** shard 内 External 提交序号，用于 deferred 按序合并 */
        uint64_t next_submit_seq = 1;
        bool stop = false;
        int inflight = 0;
        std::thread worker;
    };

    void WorkerLoop(Shard *shard);
    static size_t ShardIndex(uint64_t player_id, size_t n);
    Shard *ShardFor(uint64_t player_id);
    void WaitUntilDrainedOrDeadline(std::chrono::steady_clock::time_point deadline);
    /** 持有 shard->mu：完成一层异步；归零时 splice deferred */
    void FinishAsyncLevelLocked(Shard *shard, uint64_t player_id);

    std::mutex life_mu_;
    std::atomic<LifeState> life_{LifeState::kStopped};
    std::atomic<bool> stop_requested_{false};
    std::vector<std::unique_ptr<Shard>> shards_;
    size_t max_per_shard_ = 256;
    size_t max_global_ = 4096;
    std::atomic<size_t> pending_global_{0};
};
