/**
 * @file GameTcpGatewayLifecycle.cpp
 * @brief 连接准入、空闲检测与断线补偿。绑定表仍由 GameTcpGatewayInternal.cpp 持有。
 */
#include "GameTcpGatewayInternal.h"
#include "ReplySink.h"

#include "AoiStrip.h"
#include "Buffer.h"
#include "EventLoop.h"
#include "FormalMode.h"
#include "GameRequestTransport.h"
#include "GatewayAuthFlow.h"
#include "GatewayConnGuard.h"
#include "GatewayConnRegistry.h"
#include "GatewayDisconnectAsync.h"
#include "GatewayLogicClient.h"
#include "GatewaySessionClient.h"
#include "Logging.h"
#include "OpsMetrics.h"
#include "ProtocolHandshake.h"
#include "ServiceHealth.h"
#include "SessionHandle.h"
#include "SessionRpcClient.h"
#include "SessionStore.h"
#include "TcpConnection.h"
#include "game.pb.h"

#include <functional>
#include <sys/ioctl.h>
#include <utility>

namespace game_tcp_gateway_internal {

/**
 * @brief 单连接的周期空闲检查回调（每 0.5 秒在连接所属 IO 线程执行一次）。
 *
 * 三级超时规则：
 * 1. 未登录连接（!bound）：建连超过 20 秒仍未完成 Login/Reconnect 即主动关闭，防半连接占满 FD；
 * 2. 未握手连接（!hello_ok 且要求 Hello）：使用较短的 HelloDeadlineMs；
 * 3. 已绑定连接：使用 IdleTimeoutMs（正式环境默认较长），并在判定超时前检查 FIONREAD / read_buf，
 *    避免内核缓冲已有未读数据时误杀活跃连接。
 */
void OnIdleTimer(std::weak_ptr<TcpConnection> weak, uint64_t id) {
    std::shared_ptr<TcpConnection> c = weak.lock();
    if (!c)
        return;
    const bool hello_ok = GatewayConnGuard::Instance().HelloOk(id);
    uint32_t idle_ms = gameproto::IdleTimeoutMs();
    if (!hello_ok && ClientHelloRequired())
        idle_ms = gameproto::HelloDeadlineMs();
    // 正式环境已绑定连接的空闲超时是 1 小时。没绑上玩家的重连套接字不能跟着留着，
    // 否则 TCP 数会高于在线人数。20 秒够 Hello 和 Login，登录本身是几百毫秒。
    bool bound = false;
    {
        std::shared_lock<std::shared_mutex> lk(g_bind_mu);
        std::unordered_map<uint64_t, ConnBind>::iterator bit = g_conn_bind.find(id);
        bound = bit != g_conn_bind.end() && bit->second.player_id != 0;
    }
    if (!bound && GatewayConnGuard::Instance().ConnectedAgeMs(id) >= 20000) {
        // 退潮/半连接预期路径：记指标即可，勿用 WARN 刷屏淹没真实异常。
        OpsMetrics::Instance().IncUnboundTimeout();
        LOG_INFO << "Gateway unbound timeout conn#" << id << " hello_ok=" << hello_ok;
        c->HandleClose();
        return;
    }
    if (idle_ms < 200)
        idle_ms = 200;
    int unread = 0;
    if (c->fd() >= 0)
        ::ioctl(c->fd(), FIONREAD, &unread);
    if (unread > 0 || (c->read_buf() && c->read_buf()->readablebytes() > 0)) {
        GatewayConnGuard::Instance().NoteActivity(id, static_cast<size_t>(unread > 0 ? unread : 1));
        ScheduleIdleCheck(weak, id);
        return;
    }
    if (GatewayConnGuard::Instance().IdleExpired(id, idle_ms)) {
        OpsMetrics::Instance().IncIdleTimeout();
        LOG_WARN << "Gateway idle timeout conn#" << id << " hello_ok=" << hello_ok;
        c->HandleClose();
        return;
    }
    ScheduleIdleCheck(weak, id);
}

/** 在连接所属 EventLoop 上注册 0.5s 后触发的一次性空闲检查（内部自我续排直到断开）。 */
void ScheduleIdleCheck(std::weak_ptr<TcpConnection> weak, uint64_t id) {
    std::shared_ptr<TcpConnection> conn = weak.lock();
    if (!conn)
        return;
    conn->loop()->RunAfter(0.5, std::bind(OnIdleTimer, weak, id));
}

/**
 * @brief TcpServer 建连回调（可能在 accept 主线程触发）。
 *
 * 执行顺序：
 * 1. 摘流（ServiceHealth::draining）或 IP 建连限流不过 → 立刻 HandleClose 拒收；
 * 2. 登记 GatewayConnGuard（活动时间/限频）与 GatewayAuthFlow（alive=true, flow_gen=0）；
 * 3. 挂接 AOI 移动帧裁剪器，并清掉可能复用的 conn_id 上残留的权威 Logout 标记；
 * 4. 通过 QueueOneFunc 把空闲定时检测投递到该连接所属的子 IO EventLoop。
 */
void OnGatewayTcpConnected(const std::shared_ptr<TcpConnection> &c) {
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
    c->set_move_frame_stripper(&RewriteAoiFrameDroppingEntities);
    (void)ConsumeAuthoritativeLogout(c->id());
    std::weak_ptr<TcpConnection> weak = c;
    const uint64_t id = c->id();
    // 空闲检查要在这条连接的 IO 线程上跑。accept 线程先把任务放进队列。
    c->loop()->QueueOneFunc(std::bind(ScheduleIdleCheck, weak, id));
}

/// 断线触发 FlushBag 时的哑回包接收器：连接已关闭，回包直接丢弃即可。
class DiscardFlushReply : public ReplySink {
public:
    void SendFrame(const std::string &) override {}
};

/**
 * @brief 向 Session 层发起断线宽限标记（MarkDisconnected，非 Logout）。
 *
 * 严格非阻塞原则：
 * - 优先通过 SessionRpcClient::MarkDisconnectedAsync 发异步 bRPC；
 * - 若 RPC 不可用但本机有直连 Redis，则入队 GatewayDisconnectAsync 有界后台线程；
 * - 严禁在 Reactor IO 线程里同步访问 Redis，避免单次网络抖动拖死整条 IO 线程。
 */
void CompensateDisconnectedSession(const ConnBind &bind) {
    if (SessionRpcClient::Instance().ready()) {
        SessionRpcClient::Instance().MarkDisconnectedAsync(bind.player_id, bind.token,
                                                           bind.generation);
        OpsMetrics::Instance().IncDisconnectAccepted();
    } else if (SessionStore::Instance().Available()) {
        // 本地 Redis 兜底：后台队列，禁止在 Reactor 同步访问 Redis
        if (GatewayDisconnectAsync::Instance().EnqueueMarkDisconnected(
                bind.player_id, bind.token, bind.generation)) {
            OpsMetrics::Instance().IncDisconnectAccepted();
        } else {
            // 外层已经确认 SessionRpc 不可用，队列再满也只能记失败。
            OpsMetrics::Instance().IncDisconnectDropped();
            OpsMetrics::Instance().IncDisconnectFailed();
            LOG_WARN << "disconnect redis enqueue failed player=" << bind.player_id;
        }
    }
}

/**
 * @brief 断线时向玩家粘性所在的 GameLogic 补投一条异步 FlushBag 请求，促使其尽快刷盘背包资产。
 * @note 仅当存在明确粘性 gamelogic_instance_id 时投递，回包通过 DiscardFlushReply 丢弃。
 */
void PostDisconnectFlushBag(const ConnBind &bind, uint64_t conn_id, bool has_reg,
                            const GatewayConnRegistry::Bind &reg) {
    game::GameRequest flush_req;
    flush_req.set_seq(0);
    flush_req.set_session_token(bind.token);
    game::FlushBagReq *fb = flush_req.mutable_flush_bag();
    fb->set_player_id(bind.player_id);
    fb->set_reason("disconnect");
    std::string payload;
    if (flush_req.SerializeToString(&payload)) {
        SessionHandle h;
        h.player_id = bind.player_id;
        h.connection_id = conn_id;
        h.generation = bind.generation;
        h.session_id = bind.session_id;
        h.fence_token = bind.token;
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
        // 无 sticky 时跳过 flush，避免 BrpcTransport missing sticky 刷屏。
        if (!h.gamelogic_instance_id.empty()) {
            GameRequestTransport::Get().PostPlayerRequest(h, std::move(payload),
                                                          std::make_shared<DiscardFlushReply>());
        }
    }
}

/**
 * @brief TcpServer 断线回调（运行在该连接所属的子 IO 线程）。
 *
 * 执行顺序与两道核心护栏：
 * 1. 先摘 AuthFlow（alive=false，让在途登录/重连回调感知连接已死）与 ConnGuard；
 * 2. 在 g_bind_mu 写锁内拷出并擦除 g_conn_bind[conn_id]，出锁后再调 ForgetBind（防非递归锁自锁）；
 * 3. 护栏一（logout_done）：若该连接刚完成权威 Logout，直接返回，绝不能把已登出 Session 写回 DISCONNECTED；
 * 4. 护栏二（taken_over）：若玩家已在同网关建立了更新的连接（顶号/重连），跳过全部断线补偿防误伤新会话；
 * 5. 若确实是有效在线玩家异常断线（bind.player_id != 0）：
 *    (a) 异步通知 Session 进入 DISCONNECTED 宽限态（CompensateDisconnectedSession）；
 *    (b) 异步通知 GameLogic 执行 UnbindPlayer(reason="tcp_disconnect")（保留 Placement 供重连）；
 *    (c) 异步补投 FlushBag 刷盘背包脏数据。
 */
void OnGatewayTcpDisconnected(const std::shared_ptr<TcpConnection> &c) {
    OpsMetrics::Instance().IncTcpDisconnect();
    GatewayAuthFlow::Instance().OnDisconnected(c->id());
    GatewayConnGuard::Instance().OnDisconnected(c->id());
    ConnBind bind;
    {
        std::unique_lock<std::shared_mutex> lk(g_bind_mu);
        auto it = g_conn_bind.find(c->id());
        if (it != g_conn_bind.end()) {
            bind = it->second;
            g_conn_bind.erase(it);
        }
    }
    GatewayConnRegistry::Bind reg;
    const bool taken_over =
        GatewayConnRegistry::Instance().HasNewerBinding(c->id(), bind.player_id);
    const bool has_reg =
        !taken_over && GatewayConnRegistry::Instance().FindByConnection(c->id(), &reg);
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
        LOG_INFO << "Gateway disconnect stale conn#" << c->id() << " player_id=" << bind.player_id
                 << " generation=" << bind.generation
                 << " (player moved to a newer conn; skip MarkDisconnected/Unbind)";
        return;
    }

    if (bind.player_id != 0) {
        CompensateDisconnectedSession(bind);
        if (has_reg && !reg.gamelogic_instance_id.empty() &&
            GatewaySessionClient::Instance().ready()) {
            glrpc::UnbindPlayerRequest ureq;
            ureq.set_player_id(bind.player_id);
            ureq.set_session_id(bind.session_id);
            ureq.set_fence_token(bind.token);
            ureq.set_generation(bind.generation);
            ureq.set_reason("tcp_disconnect");
            GatewayLogicClient::Instance().UnbindPlayerAsync(reg.gamelogic_instance_id, ureq);
        }
        PostDisconnectFlushBag(bind, c->id(), has_reg, reg);
    }
    LOG_INFO << "Gateway disconnect conn#" << c->id() << " player_id=" << bind.player_id
             << " generation=" << bind.generation;
}

}  // namespace game_tcp_gateway_internal
