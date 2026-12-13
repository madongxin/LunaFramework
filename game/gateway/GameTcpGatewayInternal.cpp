/**
 * @file GameTcpGatewayInternal.cpp
 * @brief Gateway 连接回调、本机绑定、移动合并写出和断线补偿。
 *
 * 绑定表有两套：g_conn_bind 给断线时的 MarkDisconnected；
 * GatewayConnRegistry 给推送、顶号和粘性路由。写出必须回到该连接的 EventLoop。
 */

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
#include "GatewayLogicClient.h"
#include "GatewaySessionClient.h"
#include "GatewayEnterMapOrchestrator.h"
#include "GatewayLoginOrchestrator.h"
#include "GatewayLogoutPolicy.h"
#include "SessionRpcClient.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace game_tcp_gateway_internal {

// ===========================================================================
// Part 1: 连接绑定表、AOI 移动合并槽（MoveCoalesceSlot）与静默时长观测
// ===========================================================================

std::shared_mutex g_bind_mu;
std::unordered_map<uint64_t, ConnBind> g_conn_bind;  // 断线补偿用。推送和粘性路由不读这张表

// 一条连接上的移动推送只留每个实体的最新位置，并且最多每 200ms 写出一帧。
// 否则 100 人挤在同一视野时，每次移动都会往这条连接的事件循环里排一个发送回调，
// 心跳和重连回包排在这些回调后面，要等整段队列跑完才能写到 socket。
struct MoveCoalesceSlot {
    std::mutex mu;                           ///< 保护本槽全部字段；写 socket 必须在锁外执行
    uint64_t map_instance_id = 0;            ///< 最近一次移动事件所属的地图实例 ID，打包 AoiDelta 时回填
    std::unordered_map<uint64_t, game::AoiEvent> by_entity;  ///< entity_id -> 最新一条纯 MOVE 事件（旧 seq 自动覆盖）
    AoiMoveCoalesceLedger ledger;            ///< 发送账本：跟踪每个实体的待发时长、出口字节预算与在途状态
    int64_t hold_since_ms = 0;               ///< 当前移动帧因缓冲拥塞被停放（held）的起始时间戳，0 表示未停放
    bool scheduled = false;                  ///< 是否已在连接的 EventLoop 上挂了 FlushMoveSlot，防重复排定时器
    bool commit_hooked = false;              ///< 是否已向 TcpConnection 注册过 latest_move_commit_callback（仅挂一次）
    bool viewer_known = false;               ///< 是否已观测到本连接观察者自身的最新坐标（用于近/远分层计算）
    float viewer_x = 0;                      ///< 观察者自身最近 X 坐标
    float viewer_z = 0;                      ///< 观察者自身最近 Z 坐标
    SlowClientTracker slow;                  ///< 慢客户端状态机：逐级触发 Degrade → ClearSlot → Close
    std::vector<game::AoiEvent> resync;      ///< ClearSlot 清空待发槽时暂存的实体位置，后续按需补发快照重同步
    AoiOutboundBooks books;                  ///< 记录已通知实体集合与 LEAVE 墓碑（防止迟到 MOVE 在 LEAVE 后复活）
    int64_t last_park_swap_ms = 0;           ///< 上一次因内核发送队列 >16KB 而置换停放移动帧的时间戳（1 秒节流）
};

/// 全局 conn_id -> MoveCoalesceSlot 映射表；由 g_move_slots_mu 保护。
std::shared_mutex g_move_slots_mu;
std::unordered_map<uint64_t, std::shared_ptr<MoveCoalesceSlot>> g_move_slots;

/** 查找或按需创建指定连接的移动合并槽（读锁快路径，缺失时再升写锁）。 */
std::shared_ptr<MoveCoalesceSlot> GetOrCreateMoveSlot(uint64_t conn_id) {
    {
        std::shared_lock<std::shared_mutex> lk(g_move_slots_mu);
        auto it = g_move_slots.find(conn_id);
        if (it != g_move_slots.end() && it->second)
            return it->second;
    }
    std::unique_lock<std::shared_mutex> lk(g_move_slots_mu);
    auto &found = g_move_slots[conn_id];
    if (!found)
        found = std::make_shared<MoveCoalesceSlot>();
    return found;
}

/** 单调时钟当前毫秒数（不受系统校时回拨影响，用于静默时长、停放年龄与慢客户端判定）。 */
int64_t SteadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// ---------------------------------------------------------------------------
// 实时静默与停放年龄指标：按连接记录起始时间戳，每次更新重算全连接最大值并写入 Gauge。
// ---------------------------------------------------------------------------
std::mutex g_live_age_mu;
std::unordered_map<uint64_t, uint64_t> g_pending_age;  ///< conn_id -> 最老未发移动事件入槽起点（ms）
std::unordered_map<uint64_t, uint64_t> g_hold_age;     ///< conn_id -> 当前移动帧被缓冲停放的起点（ms）

/** 在已持 g_live_age_mu 的前提下，扫描所有活跃连接的起点并刷新最大值 Gauge。 */
void RecomputeLiveAgeLocked(const std::unordered_map<uint64_t, uint64_t> &bucket,
                            std::atomic<uint64_t> &gauge, int64_t now) {
    uint64_t mx = 0;
    for (const auto &kv : bucket) {
        if (kv.second == 0 || now <= static_cast<int64_t>(kv.second))
            continue;
        const uint64_t age = static_cast<uint64_t>(now - static_cast<int64_t>(kv.second));
        if (age > mx)
            mx = age;
    }
    gauge.store(mx, std::memory_order_relaxed);
}

/** 更新单条连接的起点记录（age==0 表示清零移除），并立刻重算全局最大值。 */
void PublishMaxAge(std::unordered_map<uint64_t, uint64_t> &bucket, std::atomic<uint64_t> &gauge,
                   uint64_t conn_id, uint64_t age) {
    const int64_t now = SteadyMs();
    if (age == 0)
        bucket.erase(conn_id);
    else
        bucket[conn_id] = static_cast<uint64_t>(now - static_cast<int64_t>(age));
    RecomputeLiveAgeLocked(bucket, gauge, now);
}

/** 每秒由主循环调用，推动“有待发但暂未触发事件”连接的静默年龄随时间推进。 */
void RefreshLiveAges() {
    std::lock_guard<std::mutex> lk(g_live_age_mu);
    const int64_t now = SteadyMs();
    RecomputeLiveAgeLocked(g_pending_age, ServerStats::aoi_move_pending_oldest_ms, now);
    RecomputeLiveAgeLocked(g_hold_age, ServerStats::latest_move_hold_ms, now);
    ServerStats::aoi_move_entity_max_silence_ms.store(
        ServerStats::aoi_move_pending_oldest_ms.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
}

/** 发布单连接待发移动的最老静默时长。 */
void PublishPendingAge(uint64_t conn_id, uint64_t age) {
    std::lock_guard<std::mutex> lk(g_live_age_mu);
    PublishMaxAge(g_pending_age, ServerStats::aoi_move_pending_oldest_ms, conn_id, age);
    // 静默看的是还没写出的位置等了多久。没有待发位置时必须回到 0，不能留着进程启动后的最大值。
    ServerStats::aoi_move_entity_max_silence_ms.store(
        ServerStats::aoi_move_pending_oldest_ms.load(std::memory_order_relaxed),
        std::memory_order_relaxed);
}

/** 发布单连接移动帧被停放（hold）的持续时长。 */
void PublishHoldAge(uint64_t conn_id, uint64_t age) {
    std::lock_guard<std::mutex> lk(g_live_age_mu);
    PublishMaxAge(g_hold_age, ServerStats::latest_move_hold_ms, conn_id, age);
}

/** 从账本读取该连接最老未发移动的等待时间并上报到全局指标。 */
void ObservePendingMoves(const MoveCoalesceSlot &slot, uint64_t conn_id, int64_t now) {
    const int64_t oldest = slot.ledger.MaxSilenceMs(now);
    PublishPendingAge(conn_id, oldest > 0 ? static_cast<uint64_t>(oldest) : 0);
}

/**
 * @brief 计算一条移动事件在 AOI V2 分层中的优先级：1 = 近层/本人（高频），0 = 远层（低频）。
 *
 * 当事件实体就是观察者本人时，顺便刷新 viewer_x/viewer_z 基准坐标；
 * 开启 AoiV2Layers 后，超出 AoiV2NearMeters（默认 32m）的远端实体归入远层 0。
 */
int MoveLayer(MoveCoalesceSlot *slot, uint64_t viewer, const game::AoiEvent &ev) {
    const auto &ent = ev.entity();
    if (viewer != 0 && ent.player_id() == viewer) {
        slot->viewer_known = true;
        slot->viewer_x = ent.position().x();
        slot->viewer_z = ent.position().z();
        return 1;
    }
    // 兴趣内的人同一档。分层打开时，32 米外是远层。
    if (AoiV2Layers() && viewer != 0 && slot->viewer_known && ent.has_position()) {
        const float dx = ent.position().x() - slot->viewer_x;
        const float dz = ent.position().z() - slot->viewer_z;
        const float near_m = static_cast<float>(AoiV2NearMeters());
        if (dx * dx + dz * dz > near_m * near_m)
            return 0;
    }
    return 1;
}

/** 判断响应帧是否只包含 AOI MOVE 事件（op==2）；含 ENTER(1)/LEAVE(3) 的帧不可走延迟合帧。 */
bool IsMoveOnlyAoi(const game::GameResponse &gr) {
    if (!gr.has_aoi_delta() || gr.aoi_delta().events_size() <= 0)
        return false;
    for (const auto &ev : gr.aoi_delta().events()) {
        if (ev.op() != 2)
            return false;
    }
    return true;
}

/** 断线或慢客户端踢出时删除该连接的移动合并槽，并把其静默/停放年龄归零。 */
void EraseMoveSlot(uint64_t conn_id) {
    {
        std::unique_lock<std::shared_mutex> lk(g_move_slots_mu);
        g_move_slots.erase(conn_id);
    }
    PublishPendingAge(conn_id, 0);
    PublishHoldAge(conn_id, 0);
}

/** Prometheus 采样回调：采集每条连接当前的最大移动静默时长（用于计算分位分布）。 */
void SampleConnSilence(std::vector<int64_t> *per_conn) {
    if (!per_conn)
        return;
    std::vector<std::shared_ptr<MoveCoalesceSlot>> slots;
    {
        std::shared_lock<std::shared_mutex> lk(g_move_slots_mu);
        slots.reserve(g_move_slots.size());
        for (const auto &kv : g_move_slots)
            slots.push_back(kv.second);
    }
    const int64_t now = SteadyMs();
    per_conn->reserve(slots.size());
    for (const auto &slot : slots) {
        if (!slot)
            continue;
        std::lock_guard<std::mutex> lk(slot->mu);
        const int64_t age = slot->ledger.MaxSilenceMs(now);
        if (age > 0)
            per_conn->push_back(age);
    }
}

/** Prometheus 采样回调：分别采集近层与远层实体的移动静默时长样本。 */
void SampleMoveSilence(std::vector<int64_t> *near, std::vector<int64_t> *far) {
    std::vector<std::shared_ptr<MoveCoalesceSlot>> slots;
    {
        std::shared_lock<std::shared_mutex> lk(g_move_slots_mu);
        slots.reserve(g_move_slots.size());
        for (const auto &kv : g_move_slots)
            slots.push_back(kv.second);
    }
    const int64_t now = SteadyMs();
    for (const auto &slot : slots) {
        if (!slot)
            continue;
        std::lock_guard<std::mutex> lk(slot->mu);
        slot->ledger.AppendSilence(now, near, far);
    }
}

/// 静态初始化注册器：向 OpsMetrics 挂载移动静默采样器，避免 metrics 模块反向依赖 gateway。
struct RegisterMoveSilence {
    RegisterMoveSilence() {
        OpsMetrics::SetAoiSilenceSampler(&SampleMoveSilence);
        OpsMetrics::SetConnSilenceSampler(&SampleConnSilence);
    }
};
RegisterMoveSilence g_register_move_silence;

/** 只读查找指定连接的移动合并槽（不创建新槽）。 */
std::shared_ptr<MoveCoalesceSlot> FindMoveSlot(uint64_t conn_id) {
    std::shared_lock<std::shared_mutex> lk(g_move_slots_mu);
    auto it = g_move_slots.find(conn_id);
    if (it == g_move_slots.end())
        return nullptr;
    return it->second;
}

/** 供 ControlResponseOutbox 丢弃挂起移动帧的钩子（控制队列拥塞时直接清掉该连接的移动槽）。 */
void DiscardCoalescedAoiMoves(uint64_t conn_id) { EraseMoveSlot(conn_id); }

/** 将心跳/回包/ENTER/LEAVE 等控制帧占用的字节数计入该连接出口预算，避免 MOVE 超发挤占带宽。 */
void NoteControlBudget(uint64_t conn_id, AoiWriteFrame frame, int payload_bytes) {
    std::shared_ptr<MoveCoalesceSlot> slot;
    {
        std::shared_lock<std::shared_mutex> lk(g_move_slots_mu);
        std::unordered_map<uint64_t, std::shared_ptr<MoveCoalesceSlot>>::iterator it =
            g_move_slots.find(conn_id);
        if (it == g_move_slots.end())
            return;
        slot = it->second;
    }
    if (!slot)
        return;
    std::lock_guard<std::mutex> lk(slot->mu);
    slot->ledger.NoteControlWire(frame, payload_bytes, SteadyMs());
}

/// 静态初始化注册器：向 outbox / aoi 模块反向注入丢弃回调与控制帧预算记账回调。
struct RegisterMoveDiscard {
    RegisterMoveDiscard() {
        ControlResponseOutbox::SetPendingMoveDiscard(&DiscardCoalescedAoiMoves);
        AoiSetControlBudgetFn(&NoteControlBudget);
    }
};
RegisterMoveDiscard g_register_move_discard;

// ===========================================================================
// Part 2: AOI 移动合并写出（FlushMoveSlot / ApplyMoveCommit）与慢客户端治理
// ===========================================================================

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
    // 半帧已经进了内核就等写完。还没写出第一个字节的停放帧可以换成更新的一批。
    if (live->latest_move_awaiting_write()) {
        {
            std::lock_guard<std::mutex> lk(slot->mu);
            slot->slow.NoteServerDeferred(SteadyMs());
        }
        ScheduleFlushMove(live->loop(), slot, weak, conn_id, 0.2);
        return;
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
                return;
            }
            live->ReleaseParkedMoveForSwap();
            if (live->holding_latest_move() || live->latest_move_awaiting_write()) {
                ScheduleFlushMove(live->loop(), slot, weak, conn_id, 0.2);
                return;
            }
        } else {
            // 队列已经降到 16KB。定时器负责写出，这里不能把还没进内核的帧丢掉。
            ScheduleFlushMove(live->loop(), slot, weak, conn_id, 0.2);
            return;
        }
    }
    int64_t wait_ms = 0;
    bool leftover = false;
    bool close_for_slow = false;
    game::AoiDelta delta;
    std::vector<AoiMoveStamp> picked;
    {
        std::lock_guard<std::mutex> lk(slot->mu);
        const int64_t now = SteadyMs();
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
                for (const auto &stamp : picked) {
                    auto it = slot->by_entity.find(stamp.entity_id);
                    if (it == slot->by_entity.end())
                        continue;
                    *delta.add_events() = it->second;
                }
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
    const int event_n = delta.events_size();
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
    game::GameResponse notify;
    notify.set_ok(true);
    notify.set_message("aoi");
    *notify.mutable_aoi_delta() = delta;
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

// ===========================================================================
// Part 3: 纯移动合帧入口（OfferCoalescedMove）与紧急 AOI 去重立墓碑
// ===========================================================================

/**
 * @brief 尝试将下行帧吸收进该连接的移动合并槽。
 *
 * 仅对“纯 MOVE（op==2）”的 AoiDelta 生效：
 * - 先检查 LEAVE 墓碑（TombstoneBlocksMove），拦截离屏后迟到的移动包；
 * - 按 state_seq 单调递增去重，只保留每个实体最新位置；
 * - 若该连接当前未排期，则向其 EventLoop 立刻投递 QueueFlushMove。
 * 返回 true 表示已被合并接管；返回 false 表示非纯移动帧（如 ENTER/LEAVE/业务推送），应照常立发。
 */
bool OfferCoalescedMove(const std::shared_ptr<TcpConnection> &c, const std::string &frame) {
    if (!c || !c->loop() || frame.empty())
        return false;
    std::string buf = frame;
    std::string payload;
    if (gameproto::DecodeOneFrame(&buf, &payload) != gameproto::FrameDecodeResult::Complete)
        return false;
    game::GameResponse gr;
    if (!gr.ParseFromString(payload) || !IsMoveOnlyAoi(gr))
        return false;
    std::shared_ptr<MoveCoalesceSlot> slot = GetOrCreateMoveSlot(c->id());
    uint64_t viewer = 0;
    {
        std::shared_lock<std::shared_mutex> blk(g_bind_mu);
        auto bit = g_conn_bind.find(c->id());
        if (bit != g_conn_bind.end())
            viewer = bit->second.player_id;
    }
    bool schedule = false;
    {
        std::lock_guard<std::mutex> lk(slot->mu);
        if (gr.aoi_delta().map_instance_id() != 0)
            slot->map_instance_id = gr.aoi_delta().map_instance_id();
        const int64_t now = SteadyMs();
        for (const auto &ev : gr.aoi_delta().events()) {
            const uint64_t id = ev.entity().player_id();
            if (id == 0)
                continue;
            if (TombstoneBlocksMove(slot->books, id, now)) {
                AoiNoteTombstoneReject(id);
                continue;
            }
            slot->books.notified.insert(id);
            auto &kept = slot->by_entity[id];
            // 序号不增加的移动客户端会整条丢掉。只保留更大的 state_seq。
            if (!KeepCoalescedMoveSeq(kept.has_entity(), kept.entity().state_seq(),
                                      ev.entity().state_seq()))
                continue;
            kept = ev;
            slot->ledger.Offer(id, ev.entity().state_seq(), now, MoveLayer(slot.get(), viewer, ev));
        }
        ObservePendingMoves(*slot, c->id(), SteadyMs());
        if (slot->by_entity.empty())
            return true;
        if (!slot->scheduled) {
            slot->scheduled = true;
            schedule = true;
        }
        NoteMovePendingEntities(static_cast<int>(slot->by_entity.size()));
    }
    NoteMoveOffer(schedule);
    if (!schedule)
        return true;
    const uint64_t conn_id = c->id();
    std::weak_ptr<TcpConnection> weak = c;
    QueueFlushMove(c->loop(), slot, weak, conn_id);
    return true;
}

/** 从慢客户端待重同步列表 resync 中按实体 ID 原地压缩移除指定实体。 */
void EraseResyncId(MoveCoalesceSlot *slot, uint64_t id) {
    if (!slot)
        return;
    std::vector<game::AoiEvent> &events = slot->resync;
    size_t keep = 0;
    for (size_t i = 0; i < events.size(); ++i) {
        if (events[i].entity().player_id() == id)
            continue;
        if (keep != i)
            events[keep] = events[i];
        ++keep;
    }
    events.resize(keep);
}

/// ApplyUrgentAoi 回调仿函数：避免捕获 lambda 带来额外开销。
struct EraseThisResync {
    MoveCoalesceSlot *slot = nullptr;
    void operator()(uint64_t id) const { EraseResyncId(slot, id); }
};

/**
 * @brief 在连接所属 EventLoop 上写出 ENTER(op=1) / LEAVE(op=3) 紧急 AOI 帧之前的清理钩子。
 *
 * 作用：
 * 1. 清空该实体在 MoveCoalesceSlot（by_entity / ledger / resync）中的旧移动状态；
 * 2. 对 LEAVE 立墓碑（阻挡随后迟到的旧 MOVE 把已离开实体重新画回客户端）；对 ENTER 解除墓碑；
 * 3. 调用 FilterQueuedAoiEntities 从连接发送缓冲已排队的旧 MOVE 帧中剔除这些实体，保证时序一致。
 */
void ForgetUrgentAoiFrame(const std::shared_ptr<TcpConnection> &live, const std::string &frame) {
    if (!live)
        return;
    std::string buf = frame;
    std::string payload;
    game::GameResponse gr;
    if (gameproto::DecodeOneFrame(&buf, &payload) != gameproto::FrameDecodeResult::Complete ||
        !gr.ParseFromString(payload) || !gr.has_aoi_delta())
        return;
    std::vector<std::pair<int, uint64_t>> els;
    for (const auto &ev : gr.aoi_delta().events()) {
        if ((ev.op() == 1 || ev.op() == 3) && ev.entity().player_id() != 0)
            els.emplace_back(ev.op(), ev.entity().player_id());
    }
    if (els.empty())
        return;
    std::shared_ptr<MoveCoalesceSlot> slot = GetOrCreateMoveSlot(live->id());
    std::vector<uint64_t> ids;
    ids.reserve(els.size());
    {
        std::lock_guard<std::mutex> lk(slot->mu);
        const int64_t now = SteadyMs();
        for (const auto &el : els) {
            EraseThisResync erase_resync;
            erase_resync.slot = slot.get();
            ApplyUrgentAoi(&slot->by_entity, &slot->ledger, erase_resync, &slot->books, el.first,
                           el.second, now);
            if (el.first == 1)
                AoiNoteTombstoneEnter(el.second);
            ids.push_back(el.second);
        }
    }
    FilterQueuedAoiEntities(live.get(), ids);
}

// ===========================================================================
// Part 4: 下行帧写出（WriteFrameOnConn / TrySendFrame / SendUrgentRaw）与缓冲排空
// ===========================================================================

std::unordered_set<uint64_t>
    g_authoritative_logout;  ///< 已完成权威 Logout 的 conn_id 集合（受 g_bind_mu 保护），防断线回调误写 DISCONNECTED
std::string g_gateway_id = "gw-0";            ///< 当前 Gateway 实例标识
std::atomic<bool> g_tcp_listening{false};     ///< 监听状态标志（供 HealthProbe 读取）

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
                     bool urgent, uint64_t conn_id) {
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
        ok = urgent ? live->TrySendUrgent(frame) : live->TrySend(frame);
    }
    // ENTER/LEAVE 发不出去时丢掉排队的移动包再试一次。不改这一帧的内容。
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
    }
    if (!ok) {
        AoiNoteFrameWrite(live->id(), frame, false, AoiWriteFailReason::QueueFull, false);
        return 0;
    }
    OpsMetrics::Instance().AddGatewayTxBytes(frame.size());
    OpsMetrics::Instance().AddGatewayTxFrames(1);
    AoiNoteFrameWrite(live->id(), frame, true, AoiWriteFailReason::QueueFull, false);
    return 1;
}

/// 跨线程投递到连接 EventLoop 的写任务载体；使用 bthread::CountdownEvent 兼容 bRPC 协程等待。
struct QueuedFrameWrite {
    std::weak_ptr<TcpConnection> weak_conn;
    std::string frame;
    bool urgent = false;
    uint64_t conn_id = 0;
    std::shared_ptr<bthread::CountdownEvent> done;  ///< 写完/入队后 signal，唤醒跨线程调用方
    std::shared_ptr<std::atomic<int>> queued;       ///< 带回 WriteFrameOnConn 的返回码（1/0/-1）
    void operator()() {
        queued->store(WriteFrameOnConn(weak_conn, frame, urgent, conn_id),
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
                 bool urgent) {
    std::shared_ptr<TcpConnection> c = weak_conn.lock();
    if (!c || !c->loop()) {
        AoiNoteFrameWrite(0, frame, false, AoiWriteFailReason::Closed, false);
        return -1;
    }
    const uint64_t conn_id = c->id();
    if (c->loop()->IsInLoopThread())
        return WriteFrameOnConn(weak_conn, frame, urgent, conn_id);
    QueuedFrameWrite job;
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
    if (OfferCoalescedMove(c, frame))
        return 1;
    return TrySendFrame(weak_conn, frame, false);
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

// 这条连接的 drain 回调。控制帧和可靠帧继续写下一条，不必等回包队列先清空。
void OnBoundConnDrained(const std::weak_ptr<TcpConnection> &weak_conn, uint64_t conn_id) {
    std::shared_ptr<TcpConnection> c = weak_conn.lock();
    if (c) {
        std::shared_ptr<MoveCoalesceSlot> slot = FindMoveSlot(conn_id);
        if (slot) {
            std::lock_guard<std::mutex> lk(slot->mu);
            slot->slow.NoteAnyByteWritten(SteadyMs());
        }
    }
    // 已进入发送流的控制帧不挡住队列里还没写进去的下一条。
    // ENTER/LEAVE 跟在回包后面继续写，不能等回包队列清空。
    ControlResponseOutbox::Instance().OnBufferDrained(conn_id);
    ReliableOutboxHub::Instance().OnBufferDrained(conn_id);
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
// Part 5: 本机双绑定表维护（RememberBind / ForgetBind）与权威登出标记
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
        gb.send_frame_urgent = std::bind(TrySendFrame, weak_conn, std::placeholders::_1, true);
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
    OpsMetrics::Instance().SetOnlinePlayers(GatewayConnRegistry::Instance().BoundPlayerCount());
}

// 两套表一起摘，并清可靠队列、控制回包队列和移动合并槽。
// 自己会再锁 g_bind_mu。断线路径必须先放开这把锁再调用，否则和非递归锁自锁。
void ForgetBind(uint64_t conn_id) {
    std::unique_lock<std::shared_mutex> lk(g_bind_mu);
    g_conn_bind.erase(conn_id);
    GatewayConnRegistry::Instance().Forget(conn_id);
    ReliableOutboxHub::Instance().Forget(conn_id);
    ControlResponseOutbox::Instance().Forget(conn_id);
    EraseMoveSlot(conn_id);
    OpsMetrics::Instance().SetOnlinePlayers(GatewayConnRegistry::Instance().BoundPlayerCount());
}

// Logout 确认 Session 已离线后调用。先记下 conn_id，再摘两套表。
// 随后的断线回调用这个标记跳过 MarkDisconnected，避免把刚登出的 Session 写回 DISCONNECTED。
void MarkAuthoritativeLogout(uint64_t conn_id) {
    std::unique_lock<std::shared_mutex> lk(g_bind_mu);
    g_authoritative_logout.insert(conn_id);
    g_conn_bind.erase(conn_id);
    GatewayConnRegistry::Instance().Forget(conn_id);
    ReliableOutboxHub::Instance().Forget(conn_id);
    ControlResponseOutbox::Instance().Forget(conn_id);
    EraseMoveSlot(conn_id);
    OpsMetrics::Instance().SetOnlinePlayers(GatewayConnRegistry::Instance().BoundPlayerCount());
}

/** 原子消费权威登出标记（仅 OnGatewayTcpDisconnected 与 OnGatewayTcpConnected 调用）。 */
bool ConsumeAuthoritativeLogout(uint64_t conn_id) {
    std::unique_lock<std::shared_mutex> lk(g_bind_mu);
    return g_authoritative_logout.erase(conn_id) > 0;
}

/** 只读查询权威登出标记（供重复 LogoutReq 直接返回 already offline 幂等应答）。 */
bool HasAuthoritativeLogout(uint64_t conn_id) {
    std::shared_lock<std::shared_mutex> lk(g_bind_mu);
    return g_authoritative_logout.count(conn_id) > 0;
}

/** 构造并发送公共错误响应帧（携带 error_code、人类可读 msg、原请求 seq 与 conn_id）。 */
void SendPublicErr(const std::shared_ptr<ReplySink> &sink, uint64_t conn_id, uint64_t seq,
                   const char *code, const char *msg) {
    std::string out;
    if (gameproto::EncodePublicErrorFrame(code, msg, seq, conn_id, &out) && sink)
        sink->SendFrame(out);
}

// ===========================================================================
// Part 6: 空闲超时检测、TCP 建连门禁与断线补偿链路
// ===========================================================================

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
