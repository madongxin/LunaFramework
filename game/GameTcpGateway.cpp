/**
 * @file GameTcpGateway.cpp
 * @brief TCP 网关：生命周期、Run/监听与连接回调
 */

#include "GameTcpGateway.h"
#include "GameTcpGatewayInternal.h"

#include "AoiEvidence.h"
#include "BotLoginWave.h"
#include "AoiMoveCoalesceLedger.h"
#include "AoiOutboundOrder.h"
#include "AoiStrip.h"
#include "InboundFrameBatch.h"
#include "MoveSendConfig.h"
#include "SendBufV2.h"
#include "SlowClientPolicy.h"
#include "AoiPublishQueue.h"
#include "Buffer.h"
#include "RecentSamples.h"
#include "ServerStats.h"
#include "CommandPolicy.h"
#include "ControlResponseOutbox.h"
#include "EventLoop.h"
#include "FormalMode.h"
#include "GameRequestPlayerId.h"
#include "GameRequestTransport.h"
#include "GatewayAuthFlow.h"
#include "GatewayAuthPolicy.h"
#include "GatewayConnGuard.h"
#include "GatewayConnRegistry.h"
#include "GatewayDisconnectAsync.h"
#include "GatewayIdentity.h"
#include "GatewayLoginRoute.h"
#include "HealthProbe.h"
#include "InProcessTransport.h"
#include "Logging.h"
#include "PacketTiming.h"
#include "LoginAdmission.h"
#include "MapCatalog.h"
#include "OpsMetrics.h"
#include "PlayerSerialQueue.h"
#include "ProtocolHandshake.h"
#include "ProtoFraming.h"
#include "PublicError.h"
#include "ReliableOutbox.h"
#include "ReplySink.h"
#include "ReplyStage.h"

#include <sys/ioctl.h>
#include "RpcOffloadPool.h"
#include "SceneKind.h"
#include "ServiceHealth.h"
#include "SessionHandle.h"
#include "TcpConnection.h"
#include "TcpReplySink.h"
#include "TcpServer.h"
#include "game.pb.h"
#include <atomic>
#include <bthread/countdown_event.h>
#include <butil/time.h>

#include "PushReplayStore.h"
#include "SessionStore.h"
#include "GatewayAuthClients.h"
#include "GatewayEnterMapOrchestrator.h"
#include "GatewayLoginOrchestrator.h"
#include "GatewayLogoutPolicy.h"
#include "SessionRpcClient.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace game_tcp_gateway_internal;

GameTcpGateway::GameTcpGateway(const std::string &ip, int port, const std::string &instance_id)
    : ip_(ip), port_(port), instance_id_(instance_id) {
    if (instance_id_.empty() && GatewayIdentity::Instance().ready())
        instance_id_ = GatewayIdentity::Instance().id();
    if (instance_id_.empty())
        instance_id_ = "gw-0";
    g_gateway_id = instance_id_;
}

bool GameTcpGateway::TcpListening() { return g_tcp_listening.load(std::memory_order_acquire); }

GameTcpGateway::~GameTcpGateway() {
    RequestQuit();
    if (thread_.joinable())
        thread_.join();
}

/** 启动后台线程跑 Run()；重复调用应避免（实现侧守护）。 */
void GameTcpGateway::StartInBackground() {
    thread_ = std::thread([this]() { Run(); });
}

/** 投递到 gateway loop 停止 Acceptor。 */
void GameTcpGateway::StopAccepting() {
    EventLoop *lp = loop_.load();
    TcpServer *srv = server_.load();
    if (!lp || !srv)
        return;
    lp->QueueOneFunc([srv]() { srv->StopAccepting(); });
}

/** 退出 EventLoop，使后台线程可结束。 */
void GameTcpGateway::RequestQuit() {
    EventLoop *lp = loop_.load();
    if (!lp)
        return;
    lp->QueueOneFunc([lp]() { lp->Quit(); });
}

/** 建 TcpServer、注册回调、领取 Gateway claim；Start 后本线程 Loop。 */
void GameTcpGateway::Run() {
    InProcessTransport::Instance().EnsureStarted(0);
    RpcOffloadPool::Instance().Start(0);
    GatewayDisconnectAsync::Instance().Start(4096);

    EventLoop loop;
    auto server = std::make_unique<TcpServer>(&loop, ip_.c_str(), port_);
    loop_.store(&loop);
    server_.store(server.get());
    int workers = static_cast<int>(std::thread::hardware_concurrency());
    if (workers <= 1)
        workers = 1;
    else
        --workers;
    server->SetThreadNums(workers);
    server->set_connection_callback(&OnGatewayTcpConnected);
    server->set_message_callback([this](const std::shared_ptr<TcpConnection> &c) { OnMessage(c); });
    server->set_disconnect_callback(&OnGatewayTcpDisconnected);
    loop.RunEvery(1.0, []() {
        RefreshLiveAges();
        PollLoadTestBotLoginWave();
    });
    {
        const int shared = EgressSharedClassKbit();
        const int headroom = EgressHeadroomPercent();
        const int instances = EgressGatewayInstances();
        const int per_gw = AoiMoveCoalesceLedger::EgressBudgetBytesPerSec();
        const int floor = EgressMoveFloorPercent();
        const int retrans = EgressRetransReservePercent();
        const bool enforce = EgressEnforce() || AoiV2Layers();
        LOG_INFO << "GameTcpGateway ready on " << ip_ << ":" << port_
                 << " id=" << g_gateway_id << " (session bind + grace disconnect)"
                 << " egress_shared_class_kbit=" << (shared > 0 ? shared : -1)
                 << " egress_headroom_percent=" << headroom
                 << " egress_gateway_instances=" << instances
                 << " egress_bytes_per_sec=" << per_gw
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
    server->Start();  // 子 IO 线程；本线程随后 Loop 做 accept
    loop.Loop();
    g_tcp_listening.store(false, std::memory_order_release);
    HealthProbeStore::SetGatewayTcpListening(false);
    server_.store(nullptr);
    loop_.store(nullptr);
    GatewayDisconnectAsync::Instance().Stop(std::chrono::milliseconds(2000));
    RpcOffloadPool::Instance().Stop();
}
