#pragma once

/**
 * @file OrderedPushQueue.h
 * @brief 有界、按地图保序的异步战斗输出队列（将权威结算与 Gateway bRPC 网络发送解耦）。
 *
 * 关键不变量：
 * 1. 同 map_instance_id 固定路由到同一 FIFO 车道（map_instance_id % lanes），
 *    严格保持 Cast -> Damage -> Kill -> Buff -> Telegraph -> MonsterAOI 的原有发送顺序；
 * 2. 队列满时绝不丢弃可靠事件（has_reliable=true）：阻塞等待空位（支持停服唤醒），
 *    既保顺序又不丢可靠事件；仅纯非可靠表现批次在队列满时有界丢弃并计数；
 * 3. 未启动时（如单元测试未起 bRPC 服务）自动同步直发，保持测试确定性；
 * 4. Stop() 严格排空队列中全部在途批次后再退出工作线程。
 */

#include "CombatMetrics.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace combat {

template <typename Item>
class OrderedPushQueue {
public:
    using Items = std::vector<Item>;
    using SendFn = std::function<void(Items)>;

    OrderedPushQueue() = default;
    ~OrderedPushQueue() { Stop(); }

    OrderedPushQueue(const OrderedPushQueue &) = delete;
    OrderedPushQueue &operator=(const OrderedPushQueue &) = delete;

    /** 启动异步发送车道；重复调用安全。 */
    void Start(int lanes, size_t max_pending_per_lane, SendFn sender) {
        std::lock_guard<std::mutex> lk(ctrl_mu_);
        if (running_.load(std::memory_order_acquire))
            return;
        if (lanes < 1)
            lanes = 1;
        if (lanes > 16)
            lanes = 16;
        if (max_pending_per_lane < 1)
            max_pending_per_lane = 1;
        sender_ = std::move(sender);
        max_pending_per_lane_ = max_pending_per_lane;
        lanes_.clear();
        lanes_.reserve(static_cast<size_t>(lanes));
        for (int i = 0; i < lanes; ++i)
            lanes_.push_back(std::make_unique<Lane>());
        running_.store(true, std::memory_order_release);
        for (size_t i = 0; i < lanes_.size(); ++i) {
            Lane *lane = lanes_[i].get();
            lane->worker = std::thread([this, lane]() { WorkerLoop(lane); });
        }
    }

    /** 排空全部待发批次并安全回收工作线程。 */
    void Stop() {
        std::vector<std::unique_ptr<Lane>> old_lanes;
        {
            std::lock_guard<std::mutex> lk(ctrl_mu_);
            if (!running_.exchange(false, std::memory_order_acq_rel))
                return;
            for (auto &lane : lanes_) {
                {
                    std::lock_guard<std::mutex> llk(lane->mu);
                    lane->stopping = true;
                }
                lane->not_empty.notify_all();
                lane->not_full.notify_all();
            }
            old_lanes.swap(lanes_);
        }
        for (auto &lane : old_lanes) {
            if (lane->worker.joinable())
                lane->worker.join();
        }
        std::lock_guard<std::mutex> lk(ctrl_mu_);
        sender_ = nullptr;
    }

    bool running() const { return running_.load(std::memory_order_acquire); }

    /**
     * @brief 投递一个地图有序战斗输出批次。
     * @param map_instance_id 用于分片保序的地图实例 ID。
     * @param items 不可变待发批次。
     * @param has_reliable 若包含任何可靠事件（击杀/预警/怪物生死），队列满时不丢弃而等待空位。
     * @param force_sync true 时同步发送（如单元测试 observer 场景）。
     * @return true 表示已入队或已同步发出；false 表示非可靠批次因队列满被有界丢弃。
     */
    bool Enqueue(uint64_t map_instance_id, Items items, bool has_reliable,
                 bool force_sync = false) {
        if (items.empty())
            return true;
        if (force_sync || !running_.load(std::memory_order_acquire)) {
            SendFn fn;
            {
                std::lock_guard<std::mutex> lk(ctrl_mu_);
                fn = sender_;
            }
            if (fn)
                fn(std::move(items));
            return true;
        }
        Lane *lane = nullptr;
        {
            std::lock_guard<std::mutex> lk(ctrl_mu_);
            if (!running_.load(std::memory_order_acquire) || lanes_.empty()) {
                if (sender_)
                    sender_(std::move(items));
                return true;
            }
            lane = lanes_[map_instance_id % lanes_.size()].get();
        }

        const auto now = std::chrono::steady_clock::now();
        {
            std::unique_lock<std::mutex> lk(lane->mu);
            if (lane->stopping) {
                // 停服中不再入队，可靠批次同步兜底发送，避免丢失
                lk.unlock();
                if (has_reliable) {
                    SendFn fn;
                    {
                        std::lock_guard<std::mutex> clk(ctrl_mu_);
                        fn = sender_;
                    }
                    if (fn)
                        fn(std::move(items));
                    return true;
                }
                combat_metrics::push_queue_dropped.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            if (lane->q.size() >= max_pending_per_lane_) {
                if (!has_reliable) {
                    combat_metrics::push_queue_dropped.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
                // 可靠事件绝不丢弃：等待工作线程腾出槽位，既保同图 FIFO 顺序又保可靠语义。
                lane->not_full.wait(lk, [&]() {
                    return lane->stopping || lane->q.size() < max_pending_per_lane_;
                });
            }
            lane->q.push_back(Entry{std::move(items), now});
            combat_metrics::push_queue_enqueued.fetch_add(1, std::memory_order_relaxed);
            combat_metrics::push_queue_depth.fetch_add(1, std::memory_order_relaxed);
        }
        lane->not_empty.notify_one();
        return true;
    }

private:
    struct Entry {
        Items items;
        std::chrono::steady_clock::time_point enqueued_at;
    };

    struct Lane {
        std::mutex mu;
        std::condition_variable not_empty;
        std::condition_variable not_full;
        std::deque<Entry> q;
        bool stopping = false;
        std::thread worker;
    };

    void WorkerLoop(Lane *lane) {
        while (true) {
            Entry entry;
            {
                std::unique_lock<std::mutex> lk(lane->mu);
                lane->not_empty.wait(lk, [&]() { return lane->stopping || !lane->q.empty(); });
                if (lane->q.empty()) {
                    if (lane->stopping)
                        return;
                    continue;
                }
                entry = std::move(lane->q.front());
                lane->q.pop_front();
                combat_metrics::push_queue_depth.fetch_sub(1, std::memory_order_relaxed);
            }
            lane->not_full.notify_one();

            const auto wait_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now() - entry.enqueued_at)
                                     .count();
            if (wait_us > 0) {
                combat_metrics::push_queue_wait_us.fetch_add(static_cast<uint64_t>(wait_us),
                                                             std::memory_order_relaxed);
            }
            SendFn fn = sender_;
            if (fn)
                fn(std::move(entry.items));
            combat_metrics::push_queue_sent.fetch_add(1, std::memory_order_relaxed);
        }
    }

    std::mutex ctrl_mu_;
    std::atomic<bool> running_{false};
    size_t max_pending_per_lane_ = 1024;
    SendFn sender_;
    std::vector<std::unique_ptr<Lane>> lanes_;
};

}  // namespace combat
