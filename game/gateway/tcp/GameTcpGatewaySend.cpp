/**
 * @brief 连接下行帧写入、跨线程调度及绑定回调。所有网络写入仍在原连接的 EventLoop 执行。
 */

#include "GameTcpGatewayInternal.h"
#include "ControlResponseOutbox.h"
#include "ReliableOutbox.h"
#include "GatewayLoginRoute.h"
#include "ReplySink.h"
#include "TcpConnection.h"
#include "AoiEvidence.h"
#include "PushBatchEstimate.h"
#include "AoiStrip.h"
#include "Buffer.h"
#include "EventLoop.h"
#include "GatewayConnRegistry.h"
#include "Logging.h"
#include "NetIoEnvConfig.h"
#include "OpsMetrics.h"
#include "SendBufV2.h"
#include "SendPressure.h"
#include "TcpReplySink.h"

#include <atomic>
#include <chrono>
#include <bthread/countdown_event.h>
#include <butil/time.h>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>

namespace game_tcp_gateway_internal {

/**
 * @brief 在连接所属 EventLoop 线程上真正执行单帧写出。
 *
 * @param urgent true 表示紧急/控制帧（如 ENTER/LEAVE），写出前会清移动槽立墓碑，
 *               写满时可丢弃缓冲中排队的旧 MOVE 帧腾出空间再重试一次。
 * @return  1 = 已进入应用发送缓冲或当场 write 成功（不代表内核发完或对端已收到）；
 *          0 = 缓冲队列满，帧未入队；
 *         -1 = 连接已断开或失效。
 */
int WriteFrameOnConn(const std::weak_ptr<TcpConnection> &weak_conn, const std::string &frame,
                     bool urgent, uint64_t conn_id, bool batchable) {
    std::shared_ptr<TcpConnection> live = weak_conn.lock();
    if (!live || live->state() != TcpConnection::Connected) {
        AoiNoteFrameWrite(conn_id, frame, false, AoiWriteFailReason::Closed, false);
        return -1;
    }
    if (urgent)
        ForgetUrgentAoiFrame(live, frame);
    bool ok = false;
    if (urgent && SendBufV2Enabled()) {
        const TcpConnection::ControlSendResult rc =
            live->TrySendControl(frame, true, AoiStripEntityIds(frame));
        ok = rc == TcpConnection::WrittenDirect || rc == TcpConnection::Buffered;
    } else {
        if (urgent)
            MakeRoomForControl(live.get());
        if (urgent)
            ok = live->TrySendUrgent(frame);
        else if (batchable) {
            // 仅普通战斗推送尝试利用两次 200ms 定时器之间的可写窗口。
            // 不调整准入水位，也不绕过可靠队列或仍在排队的控制回包。
            static const bool resume = [] {
                const char *v = EnvRaw("LUNASERVER_MOVE_BEFORE_COMBAT");
                return v && v[0] == '1' && v[1] == 0;
            }();
            if (resume && live->holding_latest_move() && !live->latest_move_awaiting_write() &&
                !live->ControlReplyBuffered() && !live->move_parked_on_kernel_queue() &&
                ReliableOutboxHub::Instance().Depth(conn_id) == 0 &&
                !ControlResponseOutbox::Instance().BlocksMove(conn_id)) {
                live->ResumeParkedMove();
            }
            ok = live->TrySendSmallPush(frame);
        } else
            ok = live->TrySend(frame);
    }
    // ENTER/LEAVE 或战斗表现推送发不出去时，优先淘汰同连接缓冲中排队的旧 MOVE 帧再重试一次。
    if (!ok && urgent) {
        const size_t dropped = DropQueuedAoiMoveFrames(live.get());
        bool retried = false;
        if (dropped != 0 && SendBufV2Enabled()) {
            const TcpConnection::ControlSendResult rc =
                live->TrySendControl(frame, true, AoiStripEntityIds(frame));
            retried = rc == TcpConnection::WrittenDirect || rc == TcpConnection::Buffered;
        } else if (dropped != 0) {
            retried = live->TrySendUrgent(frame);
        }
        if (retried) {
            LOG_INFO << "Gateway dropped move frames for aoi conn#" << live->id()
                     << " moves=" << dropped << " bytes=" << frame.size();
            ok = true;
        }
    } else if (!ok && batchable) {
        const size_t dropped = DropQueuedAoiMoveFrames(live.get());
        if (dropped != 0 && live->TrySendSmallPush(frame)) {
            send_pressure::NoteCombatDropMoveRescue(dropped);
            LOG_INFO << "Gateway dropped move frames for combat push conn#" << live->id()
                     << " moves=" << dropped << " bytes=" << frame.size();
            ok = true;
        }
    }
    if (!ok) {
        if (batchable)
            send_pressure::NoteCombatPushWriteFail();
        AoiNoteFrameWrite(live->id(), frame, false, AoiWriteFailReason::QueueFull, false);
        return 0;
    }
    OpsMetrics::Instance().AddGatewayTxBytes(frame.size());
    OpsMetrics::Instance().AddGatewayTxFrames(1);
    const auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    push_estimate::Observe(live->id(), now_us, frame.size(), urgent);
    AoiNoteFrameWrite(live->id(), frame, true, AoiWriteFailReason::QueueFull, false);
    return 1;
}

/// 跨线程投递到连接 EventLoop 的写任务载体；使用 bthread::CountdownEvent 兼容 bRPC 协程等待。
struct QueuedFrameWrite {
    bool batchable = false;
    std::weak_ptr<TcpConnection> weak_conn;
    std::string frame;
    bool urgent = false;
    uint64_t conn_id = 0;
    std::shared_ptr<bthread::CountdownEvent> done;  ///< 写完/入队后 signal，唤醒跨线程调用方
    std::shared_ptr<std::atomic<int>> queued;       ///< 带回 WriteFrameOnConn 的返回码（1/0/-1）
    void operator()() {
        queued->store(WriteFrameOnConn(weak_conn, frame, urgent, conn_id, batchable),
                      std::memory_order_release);
        done->signal();
    }
};

/**
 * @brief 推送与转发路径的通用安全发送入口（允许从任意线程/bthread 调用）。
 *
 * 关键不变量：
 * 1. 队列满只返回 0 丢帧/延后，绝不主动关闭连接（防止单次拥塞引发大面积 MarkDisconnected 雪崩）；
 * 2. 若调用方不在连接所属 EventLoop 线程，则投递 QueuedFrameWrite 并最多 timed_wait 200ms；
 *    若已在 EventLoop 线程则直接同步调用 WriteFrameOnConn，避免自等死锁；
 * 3. 超时后不取消已入队回调：推送序号可能已写入回放存储，取消会在存活连接上制造 server_seq 跳号。
 */
int TrySendFrame(const std::weak_ptr<TcpConnection> &weak_conn, const std::string &frame,
                 bool urgent, bool batchable) {
    std::shared_ptr<TcpConnection> c = weak_conn.lock();
    if (!c || !c->loop()) {
        AoiNoteFrameWrite(0, frame, false, AoiWriteFailReason::Closed, false);
        return -1;
    }
    const uint64_t conn_id = c->id();
    if (c->loop()->IsInLoopThread())
        return WriteFrameOnConn(weak_conn, frame, urgent, conn_id, batchable);
    QueuedFrameWrite job;
    job.batchable = batchable;
    job.weak_conn = weak_conn;
    job.frame = frame;
    job.urgent = urgent;
    job.conn_id = conn_id;
    job.done = std::make_shared<bthread::CountdownEvent>();
    job.queued = std::make_shared<std::atomic<int>>(0);
    c->loop()->QueueOneFunc(job);
    if (job.done->timed_wait(butil::milliseconds_from_now(200)) != 0) {
        OpsMetrics::Instance().IncPushSendDeferred();
        // 急送超时还没写进缓冲。返回 0，调用方继续把 LEAVE 留在差集里。
        // 已经入队的回调仍会写；写失败时下一轮再发，重复的 LEAVE 可以再收一次。
        if (urgent) {
            AoiNoteFrameWrite(conn_id, frame, false, AoiWriteFailReason::TimedWait, false);
            return 0;
        }
        return 1;
    }
    return job.queued->load(std::memory_order_acquire);
}

// Registry 的 send_frame。纯 MOVE 进合并槽；解析不了或不是纯移动的帧立刻 TrySend。
int SendCoalescedOrNow(const std::weak_ptr<TcpConnection> &weak_conn, const std::string &frame) {
    std::shared_ptr<TcpConnection> c = weak_conn.lock();
    if (!c || !c->loop())
        return -1;
    bool batchable = false;
    if (OfferCoalescedMove(c, frame, &batchable))
        return 1;
    return TrySendFrame(weak_conn, frame, false, batchable);
}

// Registry 的 send_urgent_raw。调用方必须已经在这条连接的 EventLoop 上。
int SendUrgentRaw(const std::weak_ptr<TcpConnection> &weak_conn, const std::string &frame) {
    std::shared_ptr<TcpConnection> live = weak_conn.lock();
    if (!live || live->state() != TcpConnection::Connected || !live->loop() ||
        !live->loop()->IsInLoopThread())
        return -1;
    ForgetUrgentAoiFrame(live, frame);
    // 回包队列不空时不能直接放弃。MOVE 可以等回包，ENTER/LEAVE 不行：
    // 观察者名单已经删了，这一帧写不出去客户端就一直留着旧模型。
    MakeRoomForControl(live.get());
    // ENTER/LEAVE 走控制发送流，插在 MOVE 前面。32KB 的紧急水位会在回包已经占满缓冲时一直失败，
    // 可靠队列不空又会禁止 AOI MOVE，位置更新就会停住。
    const std::vector<uint64_t> strip = AoiStripEntityIds(frame);
    TcpConnection::ControlSendResult rc = live->TrySendControl(frame, true, strip);
    if (rc == TcpConnection::Blocked) {
        const size_t dropped = DropQueuedAoiMoveFrames(live.get());
        if (dropped != 0)
            rc = live->TrySendControl(frame, true, strip);
    }
    if (rc == TcpConnection::WrittenDirect || rc == TcpConnection::Buffered) {
        OpsMetrics::Instance().AddGatewayTxBytes(frame.size());
        OpsMetrics::Instance().AddGatewayTxFrames(1);
        return 1;
    }
    const int app = live->send_buf() ? live->send_buf()->readablebytes() : 0;
    const int unsent = live->unsent_bytes();
    const int pending = app + (unsent > 0 ? unsent : 0);
    OpsMetrics::Instance().NoteReliableSendFailBytes(static_cast<uint64_t>(pending > 0 ? pending : 0));
    return rc == TcpConnection::Closed || live->state() != TcpConnection::Connected ? -1 : 0;
}

// Registry 的 close_conn。顶号时用来关旧连接，关闭动作回到这条连接自己的路径。
void CloseBoundConn(const std::weak_ptr<TcpConnection> &weak_conn) {
    std::shared_ptr<TcpConnection> c = weak_conn.lock();
    if (!c)
        return;
    TcpReplySink live(c);
    live.CloseConnection();
}

struct RunWhenConnAlive {
    std::weak_ptr<TcpConnection> weak_conn;
    std::function<void()> cb;
    void operator()() {
        std::shared_ptr<TcpConnection> live = weak_conn.lock();
        if (!live)
            return;
        if (cb)
            cb();
    }
};

// Registry 的 run_after。连接还在就排进它的 EventLoop；已经没了就在调用线程执行，避免任务悬空。
void RunAfterOnConn(const std::weak_ptr<TcpConnection> &weak_conn, double delay_sec,
                    std::function<void()> cb) {
    std::shared_ptr<TcpConnection> c = weak_conn.lock();
    if (!c) {
        if (cb)
            cb();
        return;
    }
    RunWhenConnAlive job;
    job.weak_conn = weak_conn;
    job.cb = std::move(cb);
    c->loop()->RunAfter(delay_sec, job);
}

// Registry 的 queue_on_loop。把任务投回这条连接的 EventLoop；连接或 loop 不在时在调用线程执行。
void QueueOnConn(const std::weak_ptr<TcpConnection> &weak_conn, std::function<void()> fn) {
    std::shared_ptr<TcpConnection> c = weak_conn.lock();
    if (!c || !c->loop()) {
        if (fn)
            fn();
        return;
    }
    c->loop()->QueueOneFunc(std::move(fn));
}

// ===========================================================================
// 本机双绑定表维护（RememberBind / ForgetBind）与权威登出标记
// ===========================================================================

/**
 * @brief 登录或重连成功后，将连接与会话写入本地双表并绑定全部回调。
 *
 * 写入内容：
 * 1. g_conn_bind[conn_id]           ：最小身份快照（player_id / token / session_id / generation），
 *                                     专供断线回调 OnGatewayTcpDisconnected 补偿使用；
 * 2. GatewayConnRegistry[conn_id]   ：完整路由（gamelogic / map / epoch / route_version）与发送、
 *                                     紧急发送、关闭旧连接（顶号）、定时器/跨线程调度回调；
 * 3. TcpConnection::drain_callback  ：内核发送缓冲排空后唤醒控制队列与可靠推送队列。
 *
 * @note 内部独占锁定 g_bind_mu，调用方切勿在持锁状态下调用。
 */
void RememberBind(uint64_t conn_id, uint64_t player_id, const std::string &token,
                  const std::string &session_id, uint64_t generation,
                  std::shared_ptr<ReplySink> sink, const gameproto::GatewayLoginRoute *route) {
    std::unique_lock<std::shared_mutex> lk(g_bind_mu);
    ConnBind b;
    b.player_id = player_id;
    b.token = token;
    b.session_id = session_id;
    b.generation = generation;
    g_conn_bind[conn_id] = b;

    GatewayConnRegistry::Bind gb;
    gb.player_id = player_id;
    gb.token = token;
    gb.session_id = session_id;
    gb.generation = generation;
    gb.connection_id = conn_id;
    gb.gateway_instance_id = g_gateway_id;
    if (route) {
        gb.gamelogic_instance_id = route->gamelogic_instance_id;
        gb.map_instance_id = route->map_instance_id;
        gb.map_owner_epoch = route->map_owner_epoch;
        gb.route_version = route->route_version;
    }
    if (sink) {
        std::weak_ptr<TcpConnection> weak_conn = sink->tcp_connection();
        gb.send_frame = std::bind(SendCoalescedOrNow, weak_conn, std::placeholders::_1);
        gb.send_frame_urgent = std::bind(TrySendFrame, weak_conn, std::placeholders::_1, true, false);
        gb.send_urgent_raw = std::bind(SendUrgentRaw, weak_conn, std::placeholders::_1);
        std::shared_ptr<TcpConnection> live = weak_conn.lock();
        if (live)
            live->set_drain_callback(std::bind(OnBoundConnDrained, weak_conn, conn_id));
        gb.close_conn = std::bind(CloseBoundConn, weak_conn);
        gb.run_after =
            std::bind(RunAfterOnConn, weak_conn, std::placeholders::_1, std::placeholders::_2);
        gb.queue_on_loop = std::bind(QueueOnConn, weak_conn, std::placeholders::_1);
    }
    GatewayConnRegistry::Instance().Remember(conn_id, std::move(gb));
    ResetMoveSlotForBind(conn_id, generation);
    OpsMetrics::Instance().SetOnlinePlayers(GatewayConnRegistry::Instance().BoundPlayerCount());
}

}  // namespace game_tcp_gateway_internal
