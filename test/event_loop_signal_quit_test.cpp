/**
 * 信号打在循环线程上时，Quit 路径必须写 eventfd。
 * 退出应远小于 Poll 的 1 秒超时。
 */
#include "EventLoop.h"

#include <chrono>
#include <cstdio>
#include <csignal>
#include <pthread.h>
#include <thread>

namespace {
EventLoop *g_loop = nullptr;

void OnUsr1(int) {
    if (g_loop)
        g_loop->NotifyQuitFromSignal();
}
}  // namespace

int main() {
    EventLoop loop;
    int hooks = 0;
    loop.SetBeforeQuitHook([&hooks] { ++hooks; });
    g_loop = &loop;
    std::signal(SIGUSR1, OnUsr1);

    std::thread th([&loop] { loop.Loop(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const auto t0 = std::chrono::steady_clock::now();
    if (::pthread_kill(th.native_handle(), SIGUSR1) != 0) {
        std::printf("FAIL pthread_kill\n");
        g_loop->Quit();
        th.join();
        return 1;
    }
    th.join();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    g_loop = nullptr;
    std::signal(SIGUSR1, SIG_DFL);
    if (hooks != 1) {
        std::printf("FAIL before_quit hook count=%d\n", hooks);
        return 1;
    }
    if (ms >= 500) {
        std::printf("FAIL quit took %lld ms\n", static_cast<long long>(ms));
        return 1;
    }
    std::printf("OK event_loop_signal_quit ms=%lld\n", static_cast<long long>(ms));
    return 0;
}
