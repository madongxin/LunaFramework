/**
 * @file GameTcpGateway.cpp
 * @brief TCP 网关进程内实例：独立后台线程、EventLoop + TcpServer 生命周期、监听启停与优雅退出。
 *
 * 线程架构：
 * - StartInBackground() 拉起独立主 accept 线程执行 Run()，与管理 HTTP 的主 EventLoop 彻底隔离；
 * - TcpServer 内部创建 (hardware_concurrency - 1) 个子 IO 线程（最少 1 个）分摊已建连 socket 的读写；
 * - 连接建连/消息/断线回调分别委托给 GameTcpGatewayLifecycle.cpp 与 GameTcpGatewayOnMessage.cpp。
 */

#include "GameTcpGateway.h"
#include "GameTcpGatewayInternal.h"

#include "AoiMoveCoalesceLedger.h"
#include "BotLoginWave.h"
#include "EventLoop.h"
#include "GatewayDisconnectAsync.h"
#include "GatewayIdentity.h"
#include "HealthProbe.h"
#include "InProcessTransport.h"
#include "Logging.h"
#include "MoveSendConfig.h"
#include "NetIoEnvConfig.h"
#include "RpcWorkerPool.h"
#include "TcpConnection.h"
#include "TcpServer.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

using namespace game_tcp_gateway_internal;

/**
 * @brief 构造 TCP 网关实例并确定全局稳定身份 g_gateway_id。
 *
 * 身份回落顺序：显式入参 instance_id → 已解析的 GatewayIdentity → 默认 "gw-0"。
 */
GameTcpGateway::GameTcpGateway(const std::string &ip, int port, const std::string &instance_id)
    : ip_(ip)
    , port_(port)
    , instance_id_(instance_id) {
    if (instance_id_.empty() && GatewayIdentity::Instance().ready())
        instance_id_ = GatewayIdentity::Instance().id();
    if (instance_id_.empty())
        instance_id_ = "gw-0";
    g_gateway_id = instance_id_;
}

/** 原子查询 Gateway TCP 是否已进入监听状态（供健康检查 /ready 与测试等待）。 */
bool GameTcpGateway::TcpListening() { return g_tcp_listening.load(std::memory_order_acquire); }

/** 析构兜底：向 EventLoop 发退出信号并 join 后台线程，确保无悬挂指针访问 this。 */
GameTcpGateway::~GameTcpGateway() {
    RequestQuit();
    if (thread_.joinable())
        thread_.join();
}

/** 在后台线程启动 Run()；调用方应保证单实例仅启动一次。 */
void GameTcpGateway::StartInBackground() {
    thread_ = std::thread([this]() { Run(); });
}

/** 跨线程安全地通知 Acceptor 停止接收新连接（SIGTERM 摘流阶段先停 accept 再排空在途请求）。 */
void GameTcpGateway::StopAccepting() {
    EventLoop *lp = loop_.load();
    TcpServer *srv = server_.load();
    if (!lp || !srv)
        return;
    lp->QueueOneFunc([srv]() { srv->StopAccepting(); });
}

/** 跨线程安全地唤醒并退出 Gateway 主 EventLoop，促使 Run() 进入停机收尾。 */
void GameTcpGateway::RequestQuit() {
    EventLoop *lp = loop_.load();
    if (!lp)
        return;
    lp->QueueOneFunc([lp]() { lp->Quit(); });
}

/**
 * @brief Gateway 后台线程主入口：拉起配套后台池 → 启动 TcpServer → 运行 EventLoop → 优雅停机。
 *
 * 启动与关闭顺序：
 * 1. 先启 InProcessTransport（单进程兼容）、RpcWorkerPool（登录/进图异步工作线程池）与
 *    GatewayDisconnectAsync（断线补偿队列）；
 * 2. 在本线程栈上创建 EventLoop + TcpServer，设置子 IO 线程数、建连/消息/断线回调与 1s 巡检定时器；
 * 3. 打印并校验出口带宽预算（egress budget）配置，置 g_tcp_listening=true 并进入 loop.Loop()；
 * 4. 退出循环后先摘除监听状态与原子指针，再依次排空 GatewayDisconnectAsync（最多 2s）与 RpcWorkerPool。
 */
void GameTcpGateway::Run() {
    InProcessTransport::Instance().EnsureStarted(0);
    RpcWorkerPool::Instance().Start(0);
    GatewayDisconnectAsync::Instance().Start(4096);

    EventLoop loop;
    auto server = std::make_unique<TcpServer>(&loop, ip_.c_str(), port_);
    loop_.store(&loop);
    server_.store(server.get());
    // 预留 1 核给 accept / 后台线程，其余核分配给子 IO Reactor 线程。
    int workers = static_cast<int>(std::thread::hardware_concurrency());
    if (workers <= 1)
        workers = 1;
    else
        --workers;
    server->SetThreadNums(workers);
    server->set_connection_callback(&OnGatewayTcpConnected);
    server->set_message_callback([this](const std::shared_ptr<TcpConnection> &c) { OnMessage(c); });
    server->set_disconnect_callback(&OnGatewayTcpDisconnected);
    // 每秒推进待发/停放年龄 Gauge，并轮询压测机器人登录波次汇总。
    loop.RunEvery(1.0, []() {
        RefreshLiveAges();
        PollLoadTestBotLoginWave();
    });
    // 启动期打印出口流量整形与缓冲策略快照；若旧整机预算超过共享链路配额则打告警。
    {
        const int shared = EgressSharedClassKbit();
        const int headroom = EgressHeadroomPercent();
        const int instances = EgressGatewayInstances();
        const int per_gw = AoiMoveCoalesceLedger::EgressBudgetBytesPerSec();
        const int floor = EgressMoveFloorPercent();
        const int retrans = EgressRetransReservePercent();
        const bool enforce = EgressEnforce() || AoiV2Layers();
        LOG_INFO << "GameTcpGateway ready on " << ip_ << ":" << port_ << " id=" << g_gateway_id
                 << " (session bind + grace disconnect)"
                 << " egress_shared_class_kbit=" << (shared > 0 ? shared : -1)
                 << " egress_headroom_percent=" << headroom
                 << " egress_gateway_instances=" << instances << " egress_bytes_per_sec=" << per_gw
                 << " egress_move_floor_percent=" << floor
                 << " egress_retrans_reserve_percent=" << retrans
                 << " egress_enforce=" << (enforce ? 1 : 0)
                 << " sendbuf_v2=" << (SendBufV2Enabled() ? 1 : 0)
                 << " read_backpressure=" << (ReadBackpressureEnabled() ? 1 : 0);
        if (shared > 0) {
            const int class_cap =
                static_cast<int>(static_cast<double>(shared) * 1000.0 / 8.0 * headroom / 100.0);
            const int legacy = AoiMoveCoalesceLedger::LegacyBudgetBytesPerSecWholeHost();
            if (legacy > class_cap) {
                LOG_WARN << "egress legacy LUNASERVER_EGRESS_BUDGET_MBPS on-wire (" << legacy
                         << " B/s host) exceeds shared class " << headroom << "% cap (" << class_cap
                         << " B/s)";
            }
        }
    }
    g_tcp_listening.store(true, std::memory_order_release);
    HealthProbeStore::SetGatewayTcpListening(true);
    server->Start();  // 启动子 IO 线程；本线程随后在 loop.Loop() 中负责 accept 与定时任务
    loop.Loop();
    // 停机收尾：先标记下线并置空跨线程可见指针，再排空异步断线与 RPC 工作线程池。
    g_tcp_listening.store(false, std::memory_order_release);
    HealthProbeStore::SetGatewayTcpListening(false);
    server_.store(nullptr);
    loop_.store(nullptr);
    GatewayDisconnectAsync::Instance().Stop(std::chrono::milliseconds(2000));
    RpcWorkerPool::Instance().Stop();
}
