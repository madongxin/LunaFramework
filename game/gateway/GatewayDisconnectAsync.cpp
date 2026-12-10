/**
 * @file GatewayDisconnectAsync.cpp
 * @brief GatewayDisconnectAsync 实现：有界队列、worker 生命周期与默认 SessionStore 执行
 *
 * Start/Stop 经 life_mu_ 管理 thread 交换与 join；Enqueue 仅推任务。
 * RunDefault 调用 SessionStore::MarkDisconnected。
 */

#include "GatewayDisconnectAsync.h"

#include "Logging.h"

#include "SessionStore.h"

GatewayDisconnectAsync &GatewayDisconnectAsync::Instance() {
    static GatewayDisconnectAsync inst;
    return inst;
}

GatewayDisconnectAsync::~GatewayDisconnectAsync() { Stop(std::chrono::milliseconds(2000)); }

/**
 * 启动后台补偿 worker 线程（幂等）。
 * 若存在前一次遗留的 joinable 线程，先在锁外回收后再构建新一轮 `State` 与 worker，避免持锁 join 死锁。
 */
void GatewayDisconnectAsync::Start(size_t max_queue) {
    std::thread leftover;
    {
        std::lock_guard<std::mutex> lk(life_mu_);
        if (state_ && !state_->stop.load(std::memory_order_acquire))
            return;
        if (worker_.joinable())
            leftover.swap(worker_);
    }
    if (leftover.joinable())
        leftover.join();
    std::lock_guard<std::mutex> lk(life_mu_);
    if (state_ && !state_->stop.load(std::memory_order_acquire))
        return;
    auto st = std::make_shared<State>();
    st->max_queue = max_queue > 0 ? max_queue : 4096;
    st->stop.store(false, std::memory_order_release);
    state_ = st;
    worker_ = std::thread([st] { WorkerLoop(st); });
}

/**
 * 停止接收新任务，唤醒并 join 后台 worker 线程，最后将本轮 `State` 的执行/取消计数归并到实例总计数。
 * 注意：绝不 detach 线程，确保进程退出或单测重建时不会访问已销毁的全局单例。
 */
void GatewayDisconnectAsync::Stop(std::chrono::milliseconds drain_deadline) {
    (void)drain_deadline;
    std::shared_ptr<State> st;
    std::thread to_join;
    {
        std::lock_guard<std::mutex> lk(life_mu_);
        st = state_;
        if (!st)
            return;
        st->stop.store(true, std::memory_order_release);
        st->cv.notify_all();
        if (worker_.joinable())
            to_join.swap(worker_);
    }
    if (to_join.joinable())
        to_join.join();
    std::lock_guard<std::mutex> lk(life_mu_);
    executed_.fetch_add(st->executed.load(std::memory_order_relaxed), std::memory_order_relaxed);
    cancelled_.fetch_add(st->cancelled.load(std::memory_order_relaxed), std::memory_order_relaxed);
    st->executed.store(0, std::memory_order_relaxed);
    if (state_ == st)
        state_.reset();
}

/** 返回当前是否未启动或已发出停止信号。 */
bool GatewayDisconnectAsync::stopping() const {
    std::lock_guard<std::mutex> lk(life_mu_);
    return !state_ || state_->stop.load(std::memory_order_acquire);
}

/** 返回当前活跃 `State` 中尚未完成的任务数（含正在执行的任务）。 */
size_t GatewayDisconnectAsync::pending() const {
    std::lock_guard<std::mutex> lk(life_mu_);
    return state_ ? state_->pending.load(std::memory_order_relaxed) : 0;
}

/** 返回历史累计已执行任务数 + 当前活跃 `State` 已执行任务数。 */
uint64_t GatewayDisconnectAsync::executed() const {
    std::lock_guard<std::mutex> lk(life_mu_);
    const uint64_t live = state_ ? state_->executed.load(std::memory_order_relaxed) : 0;
    return executed_.load(std::memory_order_relaxed) + live;
}

/**
 * 将一次断线标记任务压入有界队列（仅内存操作，不阻塞 Reactor 线程）。
 * - 队列达到 `max_queue` 时直接丢弃并累加 `dropped_`（按第 1 次及每 64 次抽样告警，防止日志刷屏）；
 * - 若未启动或正在停止则返回 false。
 */
bool GatewayDisconnectAsync::EnqueueMarkDisconnected(uint64_t player_id, const std::string &token,
                                                     uint64_t generation) {
    if (player_id == 0)
        return false;
    std::shared_ptr<State> st;
    {
        std::lock_guard<std::mutex> lk(life_mu_);
        st = state_;
    }
    if (!st || st->stop.load(std::memory_order_acquire))
        return false;
    {
        std::lock_guard<std::mutex> lk(st->mu);
        if (st->stop.load(std::memory_order_acquire))
            return false;
        if (st->q.size() >= st->max_queue) {
            const uint64_t n = dropped_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n == 1 || (n % 64) == 0) {
                LOG_WARN << "GatewayDisconnectAsync queue full drop player=" << player_id
                         << " dropped=" << n;
            }
            return false;
        }
        Task t;
        t.player_id = player_id;
        t.token = token;
        t.generation = generation;
        st->q.push_back(std::move(t));
        st->pending.fetch_add(1, std::memory_order_relaxed);
    }
    st->cv.notify_one();
    return true;
}

/** 单测钩子：覆盖当前活跃 `State` 的任务执行器；传空恢复默认 `SessionStore::MarkDisconnected`。 */
void GatewayDisconnectAsync::SetExecutorForTest(std::function<void(const Task &)> exec) {
    std::lock_guard<std::mutex> lk(life_mu_);
    if (!state_)
        return;
    std::lock_guard<std::mutex> qlk(state_->mu);
    state_->test_exec = std::move(exec);
}

/** 默认任务执行体：若未停止且 SessionStore 可用，执行本地 Redis `MarkDisconnected`（仅入宽限期，不登出）。 */
void GatewayDisconnectAsync::RunDefault(const std::shared_ptr<State> &st, const Task &t) {
    if (!st || st->stop.load(std::memory_order_acquire))
        return;
    if (SessionStore::Instance().Available())
        SessionStore::Instance().MarkDisconnected(t.player_id, t.token, t.generation);
}

/**
 * 后台单消费者循环：
 * - 等待队列非空或 `stop` 置位；
 * - 收到 `stop` 后取消所有未出队任务并累计 `cancelled` 后立即退出；
 * - 锁外执行单条任务并捕获异常，防止偶发异常终止补偿线程。
 */
void GatewayDisconnectAsync::WorkerLoop(std::shared_ptr<State> st) {
    for (;;) {
        Task t;
        {
            std::unique_lock<std::mutex> lk(st->mu);
            st->cv.wait(lk,
                        [&] { return st->stop.load(std::memory_order_acquire) || !st->q.empty(); });
            if (st->stop.load(std::memory_order_acquire)) {
                while (!st->q.empty()) {
                    st->q.pop_front();
                    st->cancelled.fetch_add(1, std::memory_order_relaxed);
                    st->pending.fetch_sub(1, std::memory_order_relaxed);
                }
                return;
            }
            if (st->q.empty())
                continue;
            t = std::move(st->q.front());
            st->q.pop_front();
        }
        std::function<void(const Task &)> exec;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            exec = st->test_exec;
        }
        try {
            if (st->stop.load(std::memory_order_acquire)) {
                st->cancelled.fetch_add(1, std::memory_order_relaxed);
            } else if (exec) {
                exec(t);
                st->executed.fetch_add(1, std::memory_order_relaxed);
            } else {
                RunDefault(st, t);
                st->executed.fetch_add(1, std::memory_order_relaxed);
            }
        } catch (...) {
            LOG_WARN << "GatewayDisconnectAsync exec exception player=" << t.player_id;
        }
        st->pending.fetch_sub(1, std::memory_order_relaxed);
    }
}
