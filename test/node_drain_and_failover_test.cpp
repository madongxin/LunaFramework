/**
 * @file node_drain_and_failover_test.cpp
 * @brief NodeDrainController 平滑排空状态机 + LogicFailoverGuard GameLogic 突然宕机熔断隔离单测
 */

#include "LogicFailoverGuard.h"
#include "NodeDrainController.h"
#include "PublicError.h"
#include "ServiceHealth.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

void TestNodeDrainController() {
    auto &ctrl = NodeDrainController::Instance();
    ctrl.ResetForTest();
    ServiceHealth::Instance().SetDraining(false);
    ServiceHealth::Instance().SetReady(true);

    std::atomic<size_t> active{3};
    bool hook_fired = false;
    ctrl.SetActiveCountFn([&] { return active.load(); });
    ctrl.SetOnDrainStartFn([&](const std::string &why) {
        hook_fired = (why == "rolling_test");
    });

    ctrl.BeginDrain("rolling_test", 5);
    assert(hook_fired);
    assert(ServiceHealth::Instance().draining());
    assert(!ServiceHealth::Instance().ready());
    assert(ctrl.Snapshot().state == NodeDrainState::Draining);
    assert(ctrl.Snapshot().active_count == 3);

    // 后台线程模拟在线玩家在 80ms 内平滑迁出归零
    std::thread drain_sim([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        active.store(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        active.store(0);
    });
    const bool ok = ctrl.WaitUntilDrained(15);
    drain_sim.join();
    assert(ok);
    assert(ctrl.Snapshot().state == NodeDrainState::Drained);
    assert(ctrl.Snapshot().drained);

    // 验证取消排空恢复就绪
    ctrl.ResetForTest();
    ctrl.SetActiveCountFn([] { return size_t(2); });
    ctrl.BeginDrain("cancel_me", 10);
    assert(ctrl.CancelDrain());
    assert(ctrl.Snapshot().state == NodeDrainState::Idle);
    assert(!ServiceHealth::Instance().draining());
    assert(ServiceHealth::Instance().ready());

    // 验证超时退出不无限阻塞
    ctrl.BeginDrain("timeout_case", 0);
    assert(!ctrl.WaitUntilDrained(10));

    ctrl.ResetForTest();
    ServiceHealth::Instance().SetDraining(false);
    ServiceHealth::Instance().SetReady(true);
    std::cout << "PASS: NodeDrainController\n";
}

void TestLogicFailoverGuard() {
    auto &guard = LogicFailoverGuard::Instance();
    guard.ResetForTest();
    guard.Configure(/*failure_threshold=*/3, /*quarantine_ms=*/5000, /*refresh_cooldown_ms=*/1000);

    int refresh_calls = 0;
    std::string last_dead;
    guard.SetOnQuarantineRefreshFn([&](const std::string &dead) {
        ++refresh_calls;
        last_dead = dead;
    });

    const int64_t t0 = 100000;
    // 前两次失败不触发隔离
    auto r1 = guard.ReportRpcFailure("gl-1", 112, t0);
    assert(!r1.quarantined && r1.consecutive_failures == 1);
    auto r2 = guard.ReportRpcFailure("gl-1", 112, t0 + 10);
    assert(!r2.quarantined && r2.consecutive_failures == 2);
    assert(!guard.IsQuarantined("gl-1", t0 + 10));

    // 第 3 次失败触发熔断隔离，并触发一次刷新
    auto r3 = guard.ReportRpcFailure("gl-1", 112, t0 + 20);
    assert(r3.quarantined && r3.newly_quarantined && r3.triggered_refresh);
    assert(refresh_calls == 1 && last_dead == "gl-1");
    assert(guard.IsQuarantined("gl-1", t0 + 100));

    // 宕机风暴：冷却窗口内再次失败不重复触发刷新风暴
    auto r4 = guard.ReportRpcFailure("gl-1", 112, t0 + 100);
    assert(r4.quarantined && !r4.newly_quarantined && !r4.triggered_refresh);
    assert(refresh_calls == 1);

    // 故障切换选主避开已隔离节点
    const std::vector<std::string> cands = {"gl-1", "gl-2", "gl-3"};
    assert(guard.PickHealthyFallback("gl-1", cands, t0 + 100) == "gl-2");

    // 隔离窗口过期后自动放行探测
    assert(!guard.IsQuarantined("gl-1", t0 + 6000));

    // 节点恢复后首次成功清零状态
    guard.ReportRpcFailure("gl-1", 112, t0 + 6010);
    assert(guard.IsQuarantined("gl-1", t0 + 6020));
    guard.ReportRpcSuccess("gl-1");
    assert(!guard.IsQuarantined("gl-1", t0 + 6020));

    // ERR_LOGIC_UNAVAILABLE 对客户端可重试
    assert(gameproto::ErrorCodeRetryable(gameproto::kErrLogicUnavailable));

    guard.ResetForTest();
    std::cout << "PASS: LogicFailoverGuard\n";
}

}  // namespace

int main() {
    TestNodeDrainController();
    TestLogicFailoverGuard();
    std::cout << "node_drain_and_failover_test PASS\n";
    return 0;
}
