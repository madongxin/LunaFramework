/**
 * @brief 移动合帧的调度、慢连接处理与写入确认。锁内只操作候选和账本，锁外写连接。
 */

#include "GatewayMoveSlot.h"
#include "AoiEvidence.h"
#include "Buffer.h"
#include "ControlResponseOutbox.h"
#include "EventLoop.h"
#include "GatewayConnRegistry.h"
#include "Logging.h"
#include "MoveSendConfig.h"
#include "MoveFrameBudget.h"
#include "OpsMetrics.h"
#include "PacketTiming.h"
#include "ProtoFraming.h"
#include "ReliableOutbox.h"
#include "ServerStats.h"
#include "TcpConnection.h"
#include "TcpReplySink.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace game_tcp_gateway_internal {

void FlushMoveSlot(const std::shared_ptr<MoveCoalesceSlot> &slot,
                   const std::weak_ptr<TcpConnection> &weak, uint64_t conn_id);
void OnLatestMoveCommitted(std::weak_ptr<TcpConnection> weak,
                           std::weak_ptr<MoveCoalesceSlot> wslot,
                           std::vector<TcpConnection::LatestMoveAck> ents, bool committed,
                           int bytes);

// 把下一次合并发送排进这条连接的 EventLoop。delay_sec 为 0 表示下一轮立刻执行。
void ScheduleFlushMove(EventLoop *loop, const std::shared_ptr<MoveCoalesceSlot> &slot,
                       const std::weak_ptr<TcpConnection> &weak, uint64_t conn_id,
                       double delay_sec) {
    loop->RunAfter(delay_sec, std::bind(FlushMoveSlot, slot, weak, conn_id));
}

/** 立刻向该连接的 EventLoop 投递一次 FlushMoveSlot（不经过定时器，降低首包延迟）。 */
void QueueFlushMove(EventLoop *loop, const std::shared_ptr<MoveCoalesceSlot> &slot,
                    const std::weak_ptr<TcpConnection> &weak, uint64_t conn_id) {
    loop->QueueOneFunc(std::bind(FlushMoveSlot, slot, weak, conn_id));
}

/** 本轮挑出的实体未能真正下发（如回包阻塞或编码失败），退回账本候选集等待下次再选。 */
void ReturnPickedMoves(const std::shared_ptr<MoveCoalesceSlot> &slot,
                       const std::vector<AoiMoveStamp> &picked) {
    std::lock_guard<std::mutex> lk(slot->mu);
    slot->ledger.NoteReplaced(picked);
    if (!slot->scheduled && !slot->by_entity.empty())
        slot->scheduled = true;
}

// 写回调在这条连接的 EventLoop 上进来。slot->mu 里改账本和待发集合，锁外再排下一次 flush。
// 三种回调语义：
// 1. committed == true  ：字节已写入内核/离开应用停放位，按 state_seq 匹配擦除 by_entity；
// 2. frame_bytes < 0    ：停放帧尚未发出一字节即被主动换掉（ParkSwapped），不计发送失败；
// 3. 其余（!committed） ：未能写进内核，调用 NoteReplaced 退回候选集等待重选。
void ApplyMoveCommit(const std::shared_ptr<MoveCoalesceSlot> &slot,
                     const std::shared_ptr<TcpConnection> &live,
                     std::vector<TcpConnection::LatestMoveAck> ents, bool committed,
                     int frame_bytes) {
    ServerStats::aoi_move_commit_callbacks.fetch_add(1, std::memory_order_relaxed);
    bool again = false;
    const uint64_t conn_id = live ? live->id() : 0;
    {
        std::lock_guard<std::mutex> lk(slot->mu);
        const int64_t now = SteadyMs();
        std::vector<AoiMoveStamp> stamps;
        stamps.reserve(ents.size());
        for (const auto &e : ents) {
            if (e.entity_id == 0)
                continue;
            AoiMoveStamp stamp;
            stamp.entity_id = e.entity_id;
            stamp.state_seq = e.state_seq;
            stamps.push_back(stamp);
        }
        slot->trace.Complete(now, committed, frame_bytes);
        if (committed) {
            slot->ledger.NoteKernelWrite(stamps, now, frame_bytes);
            slot->slow.NoteMoveWritten(now);
            if (frame_bytes > 0) {
                OpsMetrics::Instance().AddGatewayTxBytes(static_cast<uint64_t>(frame_bytes));
                OpsMetrics::Instance().AddGatewayTxFrames(1);
            }
            // 只擦除 state_seq 仍一致的条目；若写期间又收到更新坐标，则保留新条目下轮继续发
            for (const auto &e : ents) {
                auto it = slot->by_entity.find(e.entity_id);
                if (it == slot->by_entity.end())
                    continue;
                if (it->second.entity().state_seq() == e.state_seq)
                    slot->by_entity.erase(it);
            }
            slot->hold_since_ms = 0;
            slot->last_park_swap_ms = 0;
        } else if (frame_bytes < 0) {
            slot->ledger.NoteParkSwapped(stamps);
            slot->hold_since_ms = 0;
        } else {
            slot->ledger.NoteReplaced(stamps);
            slot->hold_since_ms = 0;
        }
        ObservePendingMoves(*slot, conn_id, now);
        again = !slot->by_entity.empty();
        slot->scheduled = again;
    }
    PublishHoldAge(conn_id, 0);
    if (!again || !live || !live->loop())
        return;
    std::weak_ptr<TcpConnection> weak = live;
    ScheduleFlushMove(live->loop(), slot, weak, conn_id, 0.0);
}

// 每条连接只挂一次。回调拿 weak_ptr：连接或槽先没了就不再改账本。
void HookMoveCommit(const std::shared_ptr<TcpConnection> &c,
                    const std::shared_ptr<MoveCoalesceSlot> &slot) {
    if (!c || !slot || slot->commit_hooked)
        return;
    slot->commit_hooked = true;
    std::weak_ptr<TcpConnection> weak = c;
    std::weak_ptr<MoveCoalesceSlot> wslot = slot;
    c->set_latest_move_commit_callback(std::bind(OnLatestMoveCommitted, weak, wslot,
                                                std::placeholders::_1, std::placeholders::_2,
                                                std::placeholders::_3));
}

/** TcpConnection 回调适配器：解开 weak_ptr 后转发给 ApplyMoveCommit。 */
void OnLatestMoveCommitted(std::weak_ptr<TcpConnection> weak,
                           std::weak_ptr<MoveCoalesceSlot> wslot,
                           std::vector<TcpConnection::LatestMoveAck> ents, bool committed,
                           int bytes) {
    std::shared_ptr<TcpConnection> live = weak.lock();
    std::shared_ptr<MoveCoalesceSlot> held = wslot.lock();
    if (!held)
        return;
    ApplyMoveCommit(held, live, std::move(ents), committed, bytes);
}

/** 调用方持有 slot.mu。按当前连接数分摊出口预算，只挑选实体，不在锁内写 socket。 */
static std::vector<AoiMoveStamp> PickMovesLocked(MoveCoalesceSlot &slot, int64_t now,
                                                int64_t *wait_ms) {
    constexpr int kMaxMoveEntities = 200;
    int64_t conns = GatewayConnRegistry::Instance().BoundPlayerCount();
    if (conns < 1)
        conns = OpsMetrics::Instance().gateway_tcp_connections();
    if (conns < 1)
        conns = 1;
    const int per = std::max(1, AoiMoveCoalesceLedger::EgressBudgetBytesPerSec() /
                                    static_cast<int>(conns));
    const int event_bytes =
        AoiExtrapolateEnabled() ? kAoiMoveExtrapEventBytes : kAoiMoveEventBytes;
    slot.ledger.SetEnforceByteBudget(EgressEnforce() || AoiV2Layers());
    return slot.ledger.Pick(now, per, event_bytes, kMaxMoveEntities, wait_ms);
}

// 返回 true 表示已经续排本轮发送，调用方无需再挑选实体。
static bool DeferParkedMove(const std::shared_ptr<MoveCoalesceSlot> &slot,
                            const std::shared_ptr<TcpConnection> &live,
                            const std::weak_ptr<TcpConnection> &weak, uint64_t conn_id) {
    if (live->holding_latest_move() || live->latest_move_awaiting_write()) {
        const auto age = live->parked_move_age_ms();
        const int unsent = live->unsent_bytes();
        const int app = live->send_buf() ? live->send_buf()->readablebytes() : 0;
        std::lock_guard<std::mutex> lk(slot->mu);
        auto &trace = slot->trace;
        trace.frame_age_ms = age;
        trace.sampled_ms = SteadyMs();
        trace.unsent = unsent;
        trace.buffered = app;
        trace.partial = live->latest_move_awaiting_write();
    }
    // 半帧已经进了内核就等写完。还没写出第一个字节的停放帧可以换成更新的一批。
    if (live->latest_move_awaiting_write()) {
        {
            std::lock_guard<std::mutex> lk(slot->mu);
            slot->slow.NoteServerDeferred(SteadyMs());
        }
        ScheduleFlushMove(live->loop(), slot, weak, conn_id, 0.2);
        return true;
    }
    if (live->holding_latest_move()) {
        {
            std::lock_guard<std::mutex> lk(slot->mu);
            slot->slow.NoteServerDeferred(SteadyMs());
        }
        live->NoteParkSample();
        if (live->move_parked_on_kernel_queue()) {
            // 队列还高于 16KB 时不写这一帧，也不每 200ms 记一次失败。
            // 满 1 秒才换成槽里的最新坐标，失败次数和等待起点都不变。
            bool swap = false;
            {
                std::lock_guard<std::mutex> lk(slot->mu);
                const int64_t now = SteadyMs();
                if (slot->last_park_swap_ms == 0)
                    slot->last_park_swap_ms = now;
                else if (now - slot->last_park_swap_ms >= 1000) {
                    slot->last_park_swap_ms = now;
                    swap = true;
                }
            }
            if (!swap) {
                ScheduleFlushMove(live->loop(), slot, weak, conn_id, 0.2);
                return true;
            }
            live->ReleaseParkedMoveForSwap();
            if (live->holding_latest_move() || live->latest_move_awaiting_write()) {
                ScheduleFlushMove(live->loop(), slot, weak, conn_id, 0.2);
                return true;
            }
        } else {
            // 队列已经降到 16KB。定时器负责写出，这里不能把还没进内核的帧丢掉。
            ScheduleFlushMove(live->loop(), slot, weak, conn_id, 0.2);
            return true;
        }
    }
    return false;
}

// 调用方持有 slot->mu。即使需要关闭连接，也先完成原有的重同步检查。
static bool EvaluateSlowClientLocked(const std::shared_ptr<MoveCoalesceSlot> &slot,
                                     uint64_t conn_id, int64_t now) {
    bool close_for_slow = false;
    const bool overflow =
        ControlResponseOutbox::Instance().Depth(conn_id) >= ControlResponseOutbox::kMaxFrames;
    const SlowClientAction slow_action = slot->slow.Evaluate(now, overflow);
    if (AoiV2Layers())
        slot->ledger.SetFarIntervalScale(slot->slow.degraded() ? 2 : 1);
    if (slow_action == SlowClientAction::Degrade) {
        if (!AoiV2Layers()) {
            slot->ledger.SetQuotaPercent(50);
            slot->ledger.SetSendIntervalMs(1000);
        }
        ServerStats::aoi_move_slow_degrade.fetch_add(1, std::memory_order_relaxed);
        LOG_INFO << "slow client degrade conn#" << conn_id;
    } else if (slow_action == SlowClientAction::ClearSlot) {
        slot->resync.clear();
        for (const auto &kv : slot->by_entity)
            slot->resync.push_back(kv.second);
        slot->by_entity.clear();
        slot->ledger.ClearPending();
        ObservePendingMoves(*slot, conn_id, now);
        ServerStats::aoi_move_slow_clear.fetch_add(1, std::memory_order_relaxed);
        LOG_INFO << "slow client clear slot conn#" << conn_id
                 << " entities=" << slot->resync.size();
    } else if (slow_action == SlowClientAction::Close) {
        ServerStats::aoi_move_slow_close.fetch_add(1, std::memory_order_relaxed);
        LOG_WARN << "slow client close conn#" << conn_id;
        close_for_slow = true;
    }
    if (slot->slow.snapshot_due() && !slot->resync.empty()) {
        if (!ReplayClearedMoves(AoiV2VisibleSet())) {
            slot->resync.clear();
            slot->slow.NoteSnapshotSent();
        } else {
            int replayed = 0;
            for (const auto &ev : slot->resync) {
                const uint64_t id = ev.entity().player_id();
                if (!ShouldReplayClearedMove(AoiV2VisibleSet(), slot->books, id, now))
                    continue;
                slot->by_entity[id] = ev;
                slot->ledger.Offer(id, ev.entity().state_seq(), now, 1);
                ++replayed;
            }
            slot->resync.clear();
            slot->slow.NoteSnapshotSent();
            if (replayed > 0)
                ServerStats::aoi_move_snapshot_resync.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return close_for_slow;
}

// TCP 接受帧后仍可能停放。此处仅维护等待时间和后续调度，写入确认仍由回调负责。
static void FinishAcceptedMove(const std::shared_ptr<MoveCoalesceSlot> &slot,
                               const std::shared_ptr<TcpConnection> &live,
                               const std::weak_ptr<TcpConnection> &weak, uint64_t conn_id,
                               int event_n, bool held) {
    bool leftover = false;
    if (held) {
        NoteMoveHold(event_n);
        {
            std::lock_guard<std::mutex> lk(slot->mu);
            const int64_t now = SteadyMs();
            if (slot->hold_since_ms == 0)
                slot->hold_since_ms = now;
            const int64_t age = now - slot->hold_since_ms;
            PublishHoldAge(conn_id, age > 0 ? static_cast<uint64_t>(age) : 0);
            ObservePendingMoves(*slot, conn_id, now);
            if (!slot->scheduled && !slot->by_entity.empty())
                slot->scheduled = true;
        }
        ScheduleFlushMove(live->loop(), slot, weak, conn_id, 0.2);
        return;
    }
    NoteMoveFlush(true, event_n);
    int pending = 0;
    {
        std::lock_guard<std::mutex> lk(slot->mu);
        const int64_t now = SteadyMs();
        ObservePendingMoves(*slot, conn_id, now);
        pending = static_cast<int>(slot->by_entity.size());
        if (pending > 0 && !slot->scheduled)
            slot->scheduled = true;
        leftover = pending > 0;
    }
    NoteMovePendingEntities(pending);
    if (leftover)
        ScheduleFlushMove(live->loop(), slot, weak, conn_id, 0.2);
}

// 挑选完成后在锁外复查可靠队列。让路或写入失败时按原路径归还候选。
static void SendPickedMoves(const std::shared_ptr<MoveCoalesceSlot> &slot,
                            const std::shared_ptr<TcpConnection> &live,
                            const std::weak_ptr<TcpConnection> &weak, uint64_t conn_id,
                            const game::GameResponse &notify, const std::vector<AoiMoveStamp> &picked) {
    const int event_n = notify.aoi_delta().events_size();
    // 回包或可靠帧还在等发送时，这一帧不能进内核。人留在槽里，等待时间不重置。
    if (ReliableOutboxHub::Instance().Depth(conn_id) > 0 ||
        ControlResponseOutbox::Instance().BlocksMove(conn_id)) {
        ReturnPickedMoves(slot, picked);
        ScheduleFlushMove(live->loop(), slot, weak, conn_id, 0.2);
        return;
    }
    // 还停在应用缓冲、定时器没接手的旧帧可以换成更新的位置。
    const size_t overwritten = DropQueuedAoiMoveFrames(live.get(), false);
    if (overwritten != 0)
        ServerStats::aoi_move_overwritten.fetch_add(overwritten, std::memory_order_relaxed);
    std::string body;
    std::string frame;
    if (!notify.SerializeToString(&body) || !gameproto::EncodeFrame(body, &frame)) {
        ReturnPickedMoves(slot, picked);
        NoteMoveFlush(false, event_n);
        ScheduleFlushMove(live->loop(), slot, weak, conn_id, 0.2);
        return;
    }
    std::vector<TcpConnection::LatestMoveAck> acks;
    acks.reserve(picked.size());
    for (const auto &stamp : picked) {
        TcpConnection::LatestMoveAck ack;
        ack.entity_id = stamp.entity_id;
        ack.state_seq = stamp.state_seq;
        acks.push_back(ack);
    }
    const bool sent = live->TrySendLatestMove(frame, acks);
    const bool held = sent && live->holding_latest_move();
    if (live->send_buf()) {
        const int app = live->send_buf()->readablebytes();
        const int unsent = live->unsent_bytes();
        NoteSendPending(app, unsent);
        AoiObserveBusySocket(conn_id, live->fd(), app, unsent);
    }
    if (sent) {
        AoiNoteTxBytes(AoiWriteFrame::Move, frame.size(), conn_id);
        AoiNoteMoveFrameSample(event_n, static_cast<int>(frame.size()));
    } else
        AoiNoteWriteFail(conn_id, AoiWriteFrame::Move, AoiWriteFailReason::QueueFull);
    if (!sent) {
        NoteMoveFlush(false, event_n);
        ServerStats::aoi_move_buffer_hold.fetch_add(1, std::memory_order_relaxed);
        // 64KB 拒绝不会回调。写失败的回调已经把人放回候选集，这里再调一次是空操作的前提是
        // NoteReplaced 对已经不在途的人不再加惩罚。为了测试里「未停放也要惩罚」，这里只在仍 in_flight 时归还。
        {
            std::lock_guard<std::mutex> lk(slot->mu);
            std::vector<AoiMoveStamp> still;
            for (const auto &stamp : picked) {
                if (slot->ledger.IsInFlight(stamp.entity_id))
                    still.push_back(stamp);
            }
            if (!still.empty())
                slot->ledger.NoteReplaced(still);
        }
        NoteMovePendingEntities(event_n);
        ScheduleFlushMove(live->loop(), slot, weak, conn_id, 0.2);
        return;
    }
    FinishAcceptedMove(slot, live, weak, conn_id, event_n, held);
}

/**
 * @brief 从 MoveCoalesceSlot 挑选本轮应发的 AOI 移动实体并打包成单帧写出。
 *
 * 线程要求：必须在该连接所属的 EventLoop 线程上运行。
 * 锁策略：慢客户端评估、预算选人与账本更新在 slot->mu 内完成；序列化与写 socket 在锁外执行。
 *
 * 主流程：
 * 1. 检查连接存活与停放态（正在写出半帧 / 内核队列 >16KB 停放，每 1 秒可换新坐标）；
 * 2. 评估 SlowClientTracker（Degrade 降频 → ClearSlot 清槽暂存 resync → Close 踢出）；
 * 3. 若可靠推送队列或控制回包队列阻塞，先让路等待 200ms，绝不让 MOVE 挤占心跳/回包；
 * 4. 按每连接出口字节预算（EgressBudget / conns）通过 ledger.Pick 选出最多 200 个实体；
 * 5. 覆盖尚未发送的旧移动帧后调用 TrySendLatestMove，按发送/停放/拒绝三种结果回写账本并续排。
 */
void FlushMoveSlot(const std::shared_ptr<MoveCoalesceSlot> &slot,
                   const std::weak_ptr<TcpConnection> &weak, uint64_t conn_id) {
    auto live = weak.lock();
    if (!slot || !live || live->state() != TcpConnection::Connected || !live->loop()) {
        if (slot) {
            std::lock_guard<std::mutex> lk(slot->mu);
            slot->by_entity.clear();
            slot->scheduled = false;
        }
        EraseMoveSlot(conn_id);
        return;
    }
    HookMoveCommit(live, slot);
    if (DeferParkedMove(slot, live, weak, conn_id))
        return;
    int64_t wait_ms = 0;
    bool close_for_slow = false;
    game::GameResponse notify;
    notify.set_ok(true);
    notify.set_message("aoi");
    auto &delta = *notify.mutable_aoi_delta();
    std::vector<AoiMoveStamp> picked;
    {
        std::lock_guard<std::mutex> lk(slot->mu);
        const int64_t now = SteadyMs();
        close_for_slow = EvaluateSlowClientLocked(slot, conn_id, now);
        if (slot->by_entity.empty()) {
            slot->scheduled = false;
        } else if (ReliableOutboxHub::Instance().Depth(conn_id) > 0 ||
                   ControlResponseOutbox::Instance().BlocksMove(conn_id)) {
            ObservePendingMoves(*slot, conn_id, now);
            wait_ms = 200;
        } else {
            picked = PickMovesLocked(*slot, now, &wait_ms);
            if (!picked.empty()) {
                delta.set_map_instance_id(slot->map_instance_id);
                size_t valid = 0;
                for (const auto &stamp : picked) {
                    auto it = slot->by_entity.find(stamp.entity_id);
                    if (it == slot->by_entity.end())
                        continue;
                    *delta.add_events() = it->second;
                    picked[valid++] = stamp;
                }
                // 估算配额可能容纳两人而真实帧只够一人。先保留超时最久的候选。
                const int limit = slot->ledger.PickWireLimit();
                if (limit >= 0 && valid > 1 &&
                    notify.ByteSizeLong() + sizeof(uint32_t) + kOnWireHeaderBytes >
                        static_cast<size_t>(limit)) {
                    size_t first = 0;
                    for (size_t i = 1; i < valid; ++i) {
                        if (slot->ledger.PendingSince(picked[i].entity_id) <
                            slot->ledger.PendingSince(picked[first].entity_id))
                            first = i;
                    }
                    std::swap(picked[0], picked[first]);
                    delta.mutable_events()->SwapElements(0, static_cast<int>(first));
                    valid = FitMoveFrame(notify, limit, kOnWireHeaderBytes);
                }
                picked.resize(valid);
                slot->ledger.NoteParked(picked);
                slot->scheduled = !slot->by_entity.empty();
            }
        }
        if (wait_ms > 0)
            slot->slow.NoteServerDeferred(now);
    }
    if (close_for_slow) {
        EraseMoveSlot(conn_id);
        live->CloseForSlowClient("slow_client");
        return;
    }
    if (wait_ms > 0) {
        ScheduleFlushMove(live->loop(), slot, weak, conn_id,
                          static_cast<double>(wait_ms) / 1000.0);
        return;
    }
    if (delta.events_size() == 0) {
        bool pending = false;
        {
            std::lock_guard<std::mutex> lk(slot->mu);
            pending = !slot->by_entity.empty();
            if (pending)
                slot->scheduled = true;
        }
        if (pending)
            ScheduleFlushMove(live->loop(), slot, weak, conn_id, 0.2);
        return;
    }
    SendPickedMoves(slot, live, weak, conn_id, notify, picked);
}

}  // namespace game_tcp_gateway_internal
