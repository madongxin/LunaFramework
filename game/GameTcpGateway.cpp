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
#ifdef WEBSERVER_ENABLE_BRPC
#include <atomic>
#include <bthread/countdown_event.h>
#include <butil/time.h>
#endif

#ifdef WEBSERVER_ENABLE_REDIS
#include "PushReplayStore.h"
#include "SessionStore.h"
#ifdef WEBSERVER_ENABLE_BRPC
#include "GatewayAuthClients.h"
#include "GatewayEnterMapOrchestrator.h"
#include "GatewayLoginOrchestrator.h"
#include "GatewayLogoutPolicy.h"
#include "SessionRpcClient.h"
#endif
#endif

#include <algorithm>
#include <atomic>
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
#ifdef WEBSERVER_ENABLE_REDIS
    GatewayDisconnectAsync::Instance().Start(4096);
#endif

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
    server->set_connection_callback([](const std::shared_ptr<TcpConnection> &c) {
        OpsMetrics::Instance().IncTcpConnect();
        if (ServiceHealth::Instance().draining()) {
            OpsMetrics::Instance().IncDrainReject();
            c->HandleClose();
            return;
        }
        const std::string lim = GatewayConnGuard::Instance().CheckConnectRate(c->fd());
        if (!lim.empty()) {
            OpsMetrics::Instance().IncConnRateLimited();
            LOG_WARN << "Gateway connect rate-limited conn#" << c->id();
            c->HandleClose();
            return;
        }
        GatewayConnGuard::Instance().OnConnected(c->id(), c->fd());
        GatewayAuthFlow::Instance().OnConnected(c->id());
        (void)ConsumeAuthoritativeLogout(c->id());
        std::weak_ptr<TcpConnection> weak = c;
        const uint64_t id = c->id();
        c->loop()->QueueOneFunc([weak, id]() { ScheduleIdleCheck(weak, id); });
    });
    server->set_message_callback([this](const std::shared_ptr<TcpConnection> &c) { OnMessage(c); });
    server->set_disconnect_callback([](const std::shared_ptr<TcpConnection> &c) {
        OpsMetrics::Instance().IncTcpDisconnect();
        GatewayAuthFlow::Instance().OnDisconnected(c->id());
        GatewayConnGuard::Instance().OnDisconnected(c->id());
        ConnBind bind;
        {
            std::lock_guard<std::mutex> lk(g_bind_mu);
            auto it = g_conn_bind.find(c->id());
            if (it != g_conn_bind.end()) {
                bind = it->second;
                g_conn_bind.erase(it);
            }
        }
#ifdef WEBSERVER_ENABLE_BRPC
        GatewayConnRegistry::Bind reg;
        const bool taken_over =
            GatewayConnRegistry::Instance().HasNewerBinding(c->id(), bind.player_id);
        const bool has_reg =
            !taken_over && GatewayConnRegistry::Instance().FindByConnection(c->id(), &reg);
#else
        const bool taken_over =
            GatewayConnRegistry::Instance().HasNewerBinding(c->id(), bind.player_id);
#endif
        // 必须在 g_bind_mu 之外 Forget：ForgetBind 会再锁同一把非递归 mutex。
        // 未绑定连接（Register 超时后客户端断开）走旧 early-return 会把 acceptor EventLoop 卡死，
        // listen backlog 堆满后所有新登录 no_response。
        ForgetBind(c->id());

        const bool logout_done = ConsumeAuthoritativeLogout(c->id());
        if (logout_done) {
            // 主动 Logout 已释放 Session；断线不得把 Session 写回 DISCONNECTED。
            return;
        }

        if (taken_over) {
            LOG_INFO << "Gateway disconnect stale conn#" << c->id() << " player_id="
                     << bind.player_id << " generation=" << bind.generation
                     << " (player moved to a newer conn; skip MarkDisconnected/Unbind)";
            return;
        }

        if (bind.player_id != 0) {
#ifdef WEBSERVER_ENABLE_REDIS
#ifdef WEBSERVER_ENABLE_BRPC
            if (SessionRpcClient::Instance().ready()) {
                SessionRpcClient::Instance().MarkDisconnectedAsync(bind.player_id, bind.token,
                                                                   bind.generation);
                OpsMetrics::Instance().IncDisconnectAccepted();
            } else
#endif
                if (SessionStore::Instance().Available()) {
                // 本地 Redis 兜底：后台队列，禁止在 Reactor 同步访问 Redis
                if (GatewayDisconnectAsync::Instance().EnqueueMarkDisconnected(
                        bind.player_id, bind.token, bind.generation)) {
                    OpsMetrics::Instance().IncDisconnectAccepted();
                } else {
#ifdef WEBSERVER_ENABLE_BRPC
                    if (SessionRpcClient::Instance().ready()) {
                        SessionRpcClient::Instance().MarkDisconnectedAsync(
                            bind.player_id, bind.token, bind.generation);
                        OpsMetrics::Instance().IncDisconnectRetried();
                        OpsMetrics::Instance().IncDisconnectAccepted();
                        LOG_WARN << "disconnect queue full, rpc fallback player=" << bind.player_id;
                    } else
#endif
                    {
                        OpsMetrics::Instance().IncDisconnectDropped();
                        OpsMetrics::Instance().IncDisconnectFailed();
                        LOG_WARN << "disconnect redis enqueue failed player=" << bind.player_id;
                    }
                }
            }
#endif
#ifdef WEBSERVER_ENABLE_BRPC
            if (has_reg && !reg.gamelogic_instance_id.empty() &&
                GatewayAuthClients::Instance().ready()) {
                glrpc::UnbindPlayerRequest ureq;
                ureq.set_player_id(bind.player_id);
                ureq.set_session_id(bind.session_id);
                ureq.set_fence_token(bind.token);
                ureq.set_generation(bind.generation);
                ureq.set_reason("tcp_disconnect");
                GatewayAuthClients::Instance().UnbindPlayerAsync(reg.gamelogic_instance_id, ureq);
            }
#endif
            game::GameRequest flush_req;
            flush_req.set_seq(0);
            flush_req.set_session_token(bind.token);
            auto *fb = flush_req.mutable_flush_bag();
            fb->set_player_id(bind.player_id);
            fb->set_reason("disconnect");
            std::string payload;
            if (flush_req.SerializeToString(&payload)) {
                class DropSink : public ReplySink {
                public:
                    void SendFrame(const std::string &) override {}
                };
                SessionHandle h;
                h.player_id = bind.player_id;
                h.connection_id = c->id();
                h.generation = bind.generation;
                h.session_id = bind.session_id;
                h.fence_token = bind.token;
#ifdef WEBSERVER_ENABLE_BRPC
                if (has_reg) {
                    h.gamelogic_instance_id = reg.gamelogic_instance_id;
                    h.map_instance_id = reg.map_instance_id;
                    h.owner_epoch = reg.map_owner_epoch;
                    h.route_version = reg.route_version;
                    if (h.session_id.empty())
                        h.session_id = reg.session_id;
                    if (h.fence_token.empty())
                        h.fence_token = reg.token;
                }
#endif
                // 无 sticky 时跳过 flush，避免 BrpcTransport missing sticky 刷屏。
                if (!h.gamelogic_instance_id.empty()) {
                    GameRequestTransport::Get().PostPlayerRequest(
                        h, std::move(payload), std::make_shared<DropSink>());
                }
            }
        }
        LOG_INFO << "Gateway disconnect conn#" << c->id() << " player_id=" << bind.player_id
                 << " generation=" << bind.generation;
    });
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
#ifdef WEBSERVER_ENABLE_REDIS
    GatewayDisconnectAsync::Instance().Stop(std::chrono::milliseconds(2000));
#endif
    RpcOffloadPool::Instance().Stop();
}
