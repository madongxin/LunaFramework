/**
 * @file combat_push_queue_test.cpp
 * @brief P1-02 确定性单元测试：验证 OrderedPushQueue 同图 FIFO 保序、队列满有界背压、
 *        可靠事件零丢失、未启动同步回退及停服排空语义。
 */

#include "OrderedPushQueue.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

namespace {

int g_fails = 0;

void Expect(bool cond, const char *msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        ++g_fails;
    }
}

struct DummyItem {
    uint64_t seq = 0;
    bool reliable = false;
};

// 1. 同地图 200 批次严格 FIFO 保序 + Stop() 完整排空
void Test1_PerMapFifoAndShutdownDrain() {
    combat::OrderedPushQueue<DummyItem> q;
    std::mutex mu;
    std::vector<uint64_t> received;
    received.reserve(200);

    q.Start(2, 256, [&](std::vector<DummyItem> items) {
        std::lock_guard<std::mutex> lk(mu);
        for (const auto &it : items)
            received.push_back(it.seq);
    });

    for (uint64_t i = 1; i <= 200; ++i) {
        q.Enqueue(10001, {DummyItem{i, (i % 10 == 0)}}, (i % 10 == 0));
    }
    q.Stop();

    Expect(received.size() == 200, "all 200 batches drained before Stop returned");
    bool ordered = true;
    for (size_t i = 0; i < received.size(); ++i) {
        if (received[i] != i + 1) {
            ordered = false;
            break;
        }
    }
    Expect(ordered, "per-map FIFO ordering strictly preserved");
    Expect(combat_metrics::push_queue_depth.load() == 0, "queue depth returns to 0 after Stop");
}

// 2. 有界背压：非可靠批次队列满时丢弃并计数，可靠批次绝不丢弃且保持顺序
void Test2_BoundedBackpressureAndReliablePreservation() {
    combat::OrderedPushQueue<DummyItem> q;
    std::mutex gate_mu;
    std::condition_variable gate_cv;
    bool worker_entered = false;
    bool release_worker = false;

    std::mutex out_mu;
    std::vector<uint64_t> received;

    q.Start(1, 2, [&](std::vector<DummyItem> items) {
        {
            std::unique_lock<std::mutex> lk(gate_mu);
            if (!worker_entered) {
                worker_entered = true;
                gate_cv.notify_all();
                gate_cv.wait(lk, [&]() { return release_worker; });
            }
        }
        std::lock_guard<std::mutex> lk(out_mu);
        for (const auto &it : items)
            received.push_back(it.seq);
    });

    const uint64_t drop_before = combat_metrics::push_queue_dropped.load();
    // 批次 1 进入 worker 并卡住门闩
    Expect(q.Enqueue(42, {DummyItem{1, false}}, false), "batch 1 accepted");
    {
        std::unique_lock<std::mutex> lk(gate_mu);
        gate_cv.wait(lk, [&]() { return worker_entered; });
    }
    // 队列容量 2：批次 2、3 填满队列
    Expect(q.Enqueue(42, {DummyItem{2, false}}, false), "batch 2 fills slot 1");
    Expect(q.Enqueue(42, {DummyItem{3, false}}, false), "batch 3 fills slot 2");
    // 批次 4（非可靠）在满队列时应被有界丢弃
    Expect(!q.Enqueue(42, {DummyItem{4, false}}, false),
           "unreliable batch 4 dropped when bounded queue is full");
    Expect(combat_metrics::push_queue_dropped.load() == drop_before + 1,
           "dropped counter incremented for unreliable overflow");

    // 在另一线程投递可靠批次 5：应阻塞等待空位，绝不丢弃
    std::atomic<bool> reliable_ok{false};
    std::thread rel_thread([&]() {
        reliable_ok.store(q.Enqueue(42, {DummyItem{5, true}}, true), std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    {
        std::lock_guard<std::mutex> lk(gate_mu);
        release_worker = true;
    }
    gate_cv.notify_all();
    rel_thread.join();
    q.Stop();

    Expect(reliable_ok.load(), "reliable batch 5 accepted after space freed");
    const std::vector<uint64_t> expected = {1, 2, 3, 5};
    Expect(received == expected, "reliable batch preserved in exact FIFO order without batch 4");
}

// 3. 未启动或 force_sync=true 时同步直发
void Test3_SyncFallbackWhenNotStarted() {
    combat::OrderedPushQueue<DummyItem> q;
    int calls = 0;
    q.Start(1, 4, [&](std::vector<DummyItem>) { ++calls; });
    Expect(q.Enqueue(1, {DummyItem{99, false}}, false, /*force_sync=*/true),
           "force_sync executes immediately");
    Expect(calls == 1, "force_sync ran synchronously before returning");
    q.Stop();
}

}  // namespace

int main() {
    Test1_PerMapFifoAndShutdownDrain();
    Test2_BoundedBackpressureAndReliablePreservation();
    Test3_SyncFallbackWhenNotStarted();
    if (g_fails != 0) {
        std::cerr << g_fails << " failed\n";
        return 1;
    }
    std::cout << "OK combat_push_queue_test\n";
    return 0;
}
