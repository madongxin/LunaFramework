/**
 * @file PlayerSerialQueue.cpp
 * @brief PlayerSerialQueue 实现：按 player_id 分片串行队列
 */

#include "PlayerSerialQueue.h"

#include "Logging.h"
#include "DispatchTiming.h"
#include "OpsMetrics.h"

#include <utility>

PlayerSerialQueue &PlayerSerialQueue::Instance() {
    static PlayerSerialQueue g;
    return g;
}

PlayerSerialQueue &PlayerSerialQueue::MapMailbox() {
    static PlayerSerialQueue g;
    return g;
}

PlayerSerialQueue::~PlayerSerialQueue() { Stop(std::chrono::milliseconds(3000)); }

size_t PlayerSerialQueue::ShardIndex(uint64_t player_id, size_t n) {
    if (n == 0)
        return 0;
    return static_cast<size_t>(player_id % n);
}

PlayerSerialQueue::Shard *PlayerSerialQueue::ShardFor(uint64_t player_id) {
    const auto s = life_.load(std::memory_order_acquire);
    if ((s != LifeState::kRunning && s != LifeState::kDraining) || shards_.empty())
        return nullptr;
    return shards_[ShardIndex(player_id, shards_.size())].get();
}

void PlayerSerialQueue::SetLimits(size_t max_per_shard, size_t max_global) {
    if (max_per_shard > 0)
        max_per_shard_ = max_per_shard;
    if (max_global > 0)
        max_global_ = max_global;
}

void PlayerSerialQueue::FinishAsyncLevelLocked(Shard *shard, uint64_t player_id) {
    auto it = shard->async_depth.find(player_id);
    if (it != shard->async_depth.end()) {
        if (--(it->second) > 0)
            return;
        shard->async_depth.erase(it);
    }
    auto dit = shard->deferred.find(player_id);
    if (dit == shard->deferred.end() || dit->second.empty()) {
        if (dit != shard->deferred.end())
            shard->deferred.erase(dit);
        return;
    }
    // 按 submit_seq 把 deferred 插回该玩家尚未执行 External 的正确位置，
    // 禁止 push_back 与主队列里尚未扫描的同玩家任务倒置（夹心调度）。
    auto &def = dit->second;
    if (shard->q.empty()) {
        shard->q.swap(def);
        shard->deferred.erase(dit);
        return;
    }
    // 没有需要插队的同玩家任务时直接追加，避免在分片锁内搬移其他玩家的任务。
    bool interleaved = false;
    for (const auto &t : shard->q) {
        if (t.kind == TaskKind::kExternal && t.player_id == player_id &&
            def.front().submit_seq < t.submit_seq) {
            interleaved = true;
            break;
        }
    }
    if (!interleaved) {
        for (auto &entry : def)
            shard->q.push_back(std::move(entry));
        shard->deferred.erase(dit);
        return;
    }
    std::deque<TaskEntry> merged;
    for (auto &t : shard->q) {
        while (!def.empty() && t.kind == TaskKind::kExternal && t.player_id == player_id &&
               def.front().submit_seq < t.submit_seq) {
            merged.push_back(std::move(def.front()));
            def.pop_front();
        }
        merged.push_back(std::move(t));
    }
    while (!def.empty()) {
        merged.push_back(std::move(def.front()));
        def.pop_front();
    }
    shard->q.swap(merged);
    shard->deferred.erase(dit);
}

void PlayerSerialQueue::Start(int shard_count) {
    std::lock_guard<std::mutex> lk(life_mu_);
    if (life_.load(std::memory_order_relaxed) != LifeState::kStopped)
        return;
    if (shard_count <= 0) {
        unsigned hc = std::thread::hardware_concurrency();
        shard_count = hc > 1 ? static_cast<int>(hc / 2) : 1;
        if (shard_count < 1)
            shard_count = 1;
    }
    shards_.reserve(static_cast<size_t>(shard_count));
    for (int i = 0; i < shard_count; ++i) {
        auto shard = std::make_unique<Shard>();
        shard->index = static_cast<unsigned>(i);
        Shard *raw = shard.get();
        shard->worker = std::thread([this, raw]() { WorkerLoop(raw); });
        shards_.push_back(std::move(shard));
    }
    pending_global_.store(0, std::memory_order_relaxed);
    stop_requested_.store(false, std::memory_order_release);
    life_.store(LifeState::kRunning, std::memory_order_release);
    LOG_INFO << "PlayerSerialQueue started shards=" << shard_count
             << " max_per_shard=" << max_per_shard_ << " max_global=" << max_global_;
}

void PlayerSerialQueue::WaitUntilDrainedOrDeadline(std::chrono::steady_clock::time_point deadline) {
    while (std::chrono::steady_clock::now() < deadline) {
        bool all_clear = true;
        size_t pending_players = 0;
        size_t pending_tasks = 0;
        for (auto &s : shards_) {
            std::lock_guard<std::mutex> qlk(s->mu);
            if (!s->q.empty() || s->inflight != 0 || !s->async_depth.empty() ||
                !s->deferred.empty()) {
                all_clear = false;
                pending_players += s->async_depth.size();
                pending_tasks += s->q.size();
                for (const auto &kv : s->deferred)
                    pending_tasks += kv.second.size();
            }
        }
        if (all_clear)
            return;
        (void)pending_players;
        (void)pending_tasks;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    size_t leftover_players = 0;
    size_t leftover_tasks = 0;
    for (auto &s : shards_) {
        std::lock_guard<std::mutex> qlk(s->mu);
        leftover_players += s->async_depth.size();
        leftover_tasks += s->q.size() + static_cast<size_t>(s->inflight);
        for (const auto &kv : s->deferred)
            leftover_tasks += kv.second.size();
    }
    LOG_WARN << "PlayerSerialQueue drain deadline: async_players=" << leftover_players
             << " pending_tasks~=" << leftover_tasks;
}

void PlayerSerialQueue::BeginDrain(std::chrono::milliseconds deadline) {
    {
        std::lock_guard<std::mutex> lk(life_mu_);
        if (life_.load(std::memory_order_relaxed) != LifeState::kRunning)
            return;
        life_.store(LifeState::kDraining, std::memory_order_release);
        LOG_INFO << "PlayerSerialQueue draining";
    }
    WaitUntilDrainedOrDeadline(std::chrono::steady_clock::now() + deadline);
}

PlayerSerialQueue::StopResult PlayerSerialQueue::Stop(std::chrono::milliseconds deadline) {
    std::unique_lock<std::mutex> lk(life_mu_);
    if (life_.load(std::memory_order_relaxed) == LifeState::kStopped)
        return StopResult::kDrained;
    stop_requested_.store(true, std::memory_order_release);
    if (life_.load(std::memory_order_relaxed) == LifeState::kRunning)
        life_.store(LifeState::kDraining, std::memory_order_release);
    lk.unlock();

    const auto drain_deadline = std::chrono::steady_clock::now() + deadline;
    WaitUntilDrainedOrDeadline(drain_deadline);
    const bool timed_out = std::chrono::steady_clock::now() >= drain_deadline;

    lk.lock();
    if (life_.load(std::memory_order_relaxed) == LifeState::kStopped)
        return timed_out ? StopResult::kTimedOut : StopResult::kDrained;

    life_.store(LifeState::kStopped, std::memory_order_release);

    size_t dropped = 0;
    for (auto &s : shards_) {
        {
            std::lock_guard<std::mutex> qlk(s->mu);
            for (auto &kv : s->deferred) {
                dropped += kv.second.size();
                while (!kv.second.empty()) {
                    kv.second.pop_front();
                    pending_global_.fetch_sub(1, std::memory_order_relaxed);
                }
            }
            s->deferred.clear();
            dropped += s->async_depth.size();
            s->async_depth.clear();
            while (!s->q.empty()) {
                s->q.pop_front();
                pending_global_.fetch_sub(1, std::memory_order_relaxed);
                ++dropped;
            }
            s->stop = true;
        }
        s->cv.notify_all();
    }
    lk.unlock();
    for (auto &s : shards_) {
        if (s->worker.joinable())
            s->worker.join();
    }
    lk.lock();
    shards_.clear();
    pending_global_.store(0, std::memory_order_relaxed);
    if (dropped > 0)
        LOG_WARN << "PlayerSerialQueue stop dropped=" << dropped;
    LOG_INFO << "PlayerSerialQueue stopped";
    if (timed_out)
        return StopResult::kTimedOut;
    return dropped > 0 ? StopResult::kCancelled : StopResult::kDrained;
}

void PlayerSerialQueue::WorkerLoop(Shard *shard) {
    for (;;) {
        TaskEntry entry;
        size_t depth = 0;
        {
            std::unique_lock<std::mutex> lk(shard->mu);
            for (;;) {
                shard->cv.wait(lk, [&]() { return shard->stop || !shard->q.empty(); });
                if (shard->stop) {
                    while (!shard->q.empty()) {
                        shard->q.pop_front();
                        pending_global_.fetch_sub(1, std::memory_order_relaxed);
                    }
                    for (auto &kv : shard->deferred) {
                        while (!kv.second.empty()) {
                            kv.second.pop_front();
                            pending_global_.fetch_sub(1, std::memory_order_relaxed);
                        }
                    }
                    shard->deferred.clear();
                    shard->async_depth.clear();
                    return;
                }
                if (shard->q.empty())
                    continue;
                entry = std::move(shard->q.front());
                shard->q.pop_front();
                // 预排队防护：Mark 前已入主队列的 External，在 depth>0 时改入 deferred
                if (entry.kind == TaskKind::kExternal) {
                    const auto dit = shard->async_depth.find(entry.player_id);
                    if (dit != shard->async_depth.end() && dit->second > 0) {
                        shard->deferred[entry.player_id].push_back(std::move(entry));
                        // pending_global 已在 TryPost 计入，不重复增减
                        continue;
                    }
                }
                depth = shard->q.size() + 1;
                ++shard->inflight;
                break;
            }
        }
        const bool player = this == &Instance();
        if (player)
            dispatch_timing::Begin(shard->index, depth);
        const auto start = player ? dispatch_timing::Clock::now() : dispatch_timing::Clock::time_point{};
        try {
            if (entry.fn)
                entry.fn();
        } catch (...) {
            LOG_ERROR << "PlayerSerialQueue: task threw";
        }
        // 异步任务只统计本次占用线程的时长，不包含后续 RPC 等待。
        if (player)
            dispatch_timing::worker[dispatch_timing::current].Note(dispatch_timing::Elapsed(start));
        pending_global_.fetch_sub(1, std::memory_order_relaxed);
        OpsMetrics::Instance().SetMailboxPending(
            static_cast<int64_t>(pending_global_.load(std::memory_order_relaxed)));
        {
            std::lock_guard<std::mutex> lk(shard->mu);
            --shard->inflight;
            if (shard->q.empty() && shard->inflight == 0)
                shard->cv.notify_all();
        }
    }
}

bool PlayerSerialQueue::TryPost(uint64_t player_id, std::function<void()> task,
                                bool ignore_global_cap) {
    if (life_.load(std::memory_order_acquire) != LifeState::kRunning)
        return false;
    if (!ignore_global_cap && pending_global_.load(std::memory_order_relaxed) >= max_global_)
        return false;
    Shard *shard = ShardFor(player_id);
    if (!shard)
        return false;
    TaskEntry entry;
    entry.player_id = player_id;
    entry.kind = TaskKind::kExternal;
    entry.fn = std::move(task);
    {
        std::lock_guard<std::mutex> lk(shard->mu);
        if (shard->stop)
            return false;
        entry.submit_seq = shard->next_submit_seq++;
        const size_t shard_limit = max_per_shard_;
        const auto dit = shard->async_depth.find(player_id);
        if (dit != shard->async_depth.end() && dit->second > 0) {
            auto &dq = shard->deferred[player_id];
            if (!ignore_global_cap && dq.size() + shard->q.size() >= shard_limit)
                return false;
            dq.push_back(std::move(entry));
            pending_global_.fetch_add(1, std::memory_order_relaxed);
            OpsMetrics::Instance().SetMailboxPending(
                static_cast<int64_t>(pending_global_.load(std::memory_order_relaxed)));
            return true;
        }
        if (!ignore_global_cap && shard->q.size() >= shard_limit)
            return false;
        shard->q.push_back(std::move(entry));
        pending_global_.fetch_add(1, std::memory_order_relaxed);
        OpsMetrics::Instance().SetMailboxPending(
            static_cast<int64_t>(pending_global_.load(std::memory_order_relaxed)));
    }
    shard->cv.notify_one();
    return true;
}

void PlayerSerialQueue::MarkAsyncInFlight(uint64_t player_id) {
    Shard *shard = ShardFor(player_id);
    if (!shard)
        return;
    std::lock_guard<std::mutex> lk(shard->mu);
    shard->async_depth[player_id] += 1;
}

void PlayerSerialQueue::ClearAsyncInFlight(uint64_t player_id) {
    CompleteAsyncInFlight(player_id, nullptr);
}

bool PlayerSerialQueue::CompleteAsyncInFlight(uint64_t player_id,
                                              std::function<void()> completion) {
    Shard *shard = ShardFor(player_id);
    if (!shard)
        return false;
    if (!completion) {
        {
            std::lock_guard<std::mutex> lk(shard->mu);
            FinishAsyncLevelLocked(shard, player_id);
        }
        shard->cv.notify_one();
        return true;
    }
    auto wrapped = [this, player_id, completion = std::move(completion)]() mutable {
        if (completion)
            completion();
        Shard *s = ShardFor(player_id);
        if (!s)
            return;
        {
            std::lock_guard<std::mutex> lk(s->mu);
            FinishAsyncLevelLocked(s, player_id);
        }
        s->cv.notify_one();
    };
    TaskEntry entry;
    entry.player_id = player_id;
    entry.kind = TaskKind::kAsyncCompletion;
    entry.fn = std::move(wrapped);
    {
        std::lock_guard<std::mutex> lk(shard->mu);
        shard->q.push_front(std::move(entry));
        pending_global_.fetch_add(1, std::memory_order_relaxed);
    }
    shard->cv.notify_one();
    return true;
}

bool PlayerSerialQueue::IsAsyncInFlight(uint64_t player_id) const {
    const auto s = life_.load(std::memory_order_acquire);
    if ((s != LifeState::kRunning && s != LifeState::kDraining) || shards_.empty())
        return false;
    Shard *shard = shards_[ShardIndex(player_id, shards_.size())].get();
    std::lock_guard<std::mutex> lk(shard->mu);
    const auto it = shard->async_depth.find(player_id);
    return it != shard->async_depth.end() && it->second > 0;
}

void PlayerSerialQueue::Post(uint64_t player_id, std::function<void()> task) {
    if (!TryPost(player_id, std::move(task))) {
        LOG_WARN << "PlayerSerialQueue overload drop player_id=" << player_id
                 << " pending=" << pending_global_.load(std::memory_order_relaxed);
    }
}

size_t PlayerSerialQueue::QueuedOnShard(uint64_t key) const {
    if (!started() || shards_.empty())
        return 0;
    Shard *shard = shards_[ShardIndex(key, shards_.size())].get();
    std::lock_guard<std::mutex> lk(shard->mu);
    return shard->q.size();
}

void PlayerSerialQueue::DrainForTest() {
    if (!started())
        return;
    for (auto &s : shards_) {
        std::unique_lock<std::mutex> lk(s->mu);
        s->cv.wait(lk, [&]() {
            return s->q.empty() && s->inflight == 0 && s->async_depth.empty() &&
                   s->deferred.empty();
        });
    }
}
