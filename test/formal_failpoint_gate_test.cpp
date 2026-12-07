/**
 * @file formal_failpoint_gate_test.cpp
 * @brief 验证 Formal 模式硬屏蔽 failpoint，以及 GatewayConnRegistry::Remember 放锁后关闭旧连接不自锁。
 */
#include "FailpointEnvConfig.h"
#include "GatewayConnRegistry.h"

#include <cstdio>
#include <cstdlib>

namespace {

int g_fails = 0;

void Expect(bool cond, const char *msg) {
    if (cond)
        return;
    std::printf("FAIL: %s\n", msg);
    ++g_fails;
}

void TestFormalBlocksFailpoints() {
    ::unsetenv("LUNASERVER_FORMAL");
    ::setenv("LUNASERVER_FAILPOINT_DELAY_MS", "250", 1);
    ::setenv("LUNASERVER_FAILPOINT_ABORT_AFTER_COMMIT", "1", 1);
    Expect(FailpointDelayMsFromEnv() == 250, "non-formal reads delay failpoint");
    Expect(FailpointAbortAfterCommitFromEnv(), "non-formal reads abort failpoint");

    ::setenv("LUNASERVER_FORMAL", "1", 1);
    Expect(FailpointDelayMsFromEnv() == 0, "formal forces delay failpoint off");
    Expect(!FailpointAbortAfterCommitFromEnv(), "formal forces abort failpoint off");

    ::unsetenv("LUNASERVER_FORMAL");
    ::unsetenv("LUNASERVER_FAILPOINT_DELAY_MS");
    ::unsetenv("LUNASERVER_FAILPOINT_ABORT_AFTER_COMMIT");
    Expect(FailpointDelayMsFromEnv() == 0, "unset delay is 0");
    Expect(!FailpointAbortAfterCommitFromEnv(), "unset abort is false");
}

void TestRememberClosePreviousDoesNotDeadlock() {
    auto &reg = GatewayConnRegistry::Instance();
    bool closed_old = false;
    GatewayConnRegistry::Bind b1;
    b1.player_id = 88001;
    b1.session_id = "sess-old-reenter";
    b1.token = "tok-1";
    b1.generation = 1;
    b1.close_conn = [&]() {
        closed_old = true;
        // 同步重入 Forget，若 Remember 持锁调用 close_previous 会直接自锁
        reg.Forget(1001);
    };
    reg.Remember(1001, b1);

    GatewayConnRegistry::Bind b2;
    b2.player_id = 88001;
    b2.session_id = "sess-new-reenter";
    b2.token = "tok-2";
    b2.generation = 2;
    reg.Remember(1002, b2);

    Expect(closed_old, "remember closes previous connection for same player");
    GatewayConnRegistry::Bind cur;
    Expect(reg.FindByPlayer(88001, &cur) && cur.connection_id == 1002,
           "new connection remains bound after old close re-enters Forget");
    Expect(!reg.FindByConnection(1001, &cur), "old connection forgotten");
    reg.Forget(1002);
}

}  // namespace

int main() {
    TestFormalBlocksFailpoints();
    TestRememberClosePreviousDoesNotDeadlock();
    if (g_fails != 0) {
        std::printf("formal_failpoint_gate_test FAIL count=%d\n", g_fails);
        return 1;
    }
    std::printf("PASS formal_failpoint_gate_test\n");
    return 0;
}
