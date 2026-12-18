/**
 * @brief 移动槽登记、移动事件合并、静默观测及连接解绑。绑定与写出见 GameTcpGatewaySend.cpp。
 */

#include "GameTcpGatewayInternal.h"
#include "ReplySink.h"
#include "TcpConnection.h"
#include "GatewayMoveSlot.h"
#include "AoiEvidence.h"
#include "ReplyTraffic.h"
#include "AoiStrip.h"
#include "ControlResponseOutbox.h"
#include "GatewayConnRegistry.h"
#include "MoveSendConfig.h"
#include "Logging.h"
#include "OpsMetrics.h"
#include "PacketTiming.h"
#include "ProtoFraming.h"
#include "PublicError.h"
#include "ReliableOutbox.h"
#include "ServerStats.h"
#include "TcpReplySink.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace game_tcp_gateway_internal {

std::shared_mutex g_bind_mu;
std::unordered_map<uint64_t, ConnBind> g_conn_bind;  // 断线补偿用。推送和粘性路由不读这张表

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

// 仅由主循环调用。先快照连接表，再逐个尝试取槽锁，不与写完成回调反向嵌套。
static void TraceOldestMove(int64_t now) {
    static int64_t next_sample = 0;
    if (now < next_sample)
        return;
    next_sample = now + 10000;
    std::vector<std::pair<uint64_t, std::shared_ptr<MoveCoalesceSlot>>> slots;
    {
        std::shared_lock<std::shared_mutex> lk(g_move_slots_mu);
        slots.assign(g_move_slots.begin(), g_move_slots.end());
    }
    AoiMoveCoalesceLedger::PendingInfo oldest;
    uint64_t conn = 0, map = 0;
    bool scheduled = false, held = false, present = false;
    MoveHoldTrace trace;
    for (const auto &kv : slots) {
        if (!kv.second)
            continue;
        auto &slot = *kv.second;
        std::unique_lock<std::mutex> lk(slot.mu, std::try_to_lock);
        if (!lk)
            continue;
        const auto item = slot.ledger.OldestPending(now);
        if (item.age_ms <= oldest.age_ms)
            continue;
        oldest = item;
        conn = kv.first;
        map = slot.map_instance_id;
        held = slot.hold_since_ms > 0;
        trace = slot.trace;
        scheduled = slot.scheduled;
        present = slot.by_entity.count(item.id) != 0;
    }
    if (oldest.age_ms < 3000)
        return;
    LOG_WARN << "[aoi_stall] conn=" << conn << " map=" << map << " entity=" << oldest.id
             << " seq=" << oldest.seq << " age_ms=" << oldest.age_ms << " layer=" << oldest.layer
             << " in_flight=" << oldest.in_flight << " attempts=" << oldest.attempts
             << " present=" << present << " scheduled=" << scheduled << " held=" << held
             << " since_commit_ms=" << (trace.last_commit_ms ? now - trace.last_commit_ms : -1)
             << " swaps=" << trace.swaps << " replacements=" << trace.replacements
             << " sample_age_ms=" << (trace.sampled_ms ? now - trace.sampled_ms : -1)
             << " frame_hold_ms=" << (trace.sampled_ms ? trace.frame_age_ms : -1)
             << " partial=" << (trace.sampled_ms && trace.partial)
             << " unsent=" << (trace.sampled_ms ? trace.unsent : -1)
             << " app_bytes=" << (trace.sampled_ms ? trace.buffered : -1)
             << " reliable_depth=" << ReliableOutboxHub::Instance().Depth(conn)
             << " control_blocked=" << ControlResponseOutbox::Instance().BlocksMove(conn);
}

/** 每秒由主循环调用，推动“有待发但暂未触发事件”连接的静默年龄随时间推进。 */
void RefreshLiveAges() {
    if (ServerStats::aoi_move_pending_oldest_ms.load(std::memory_order_relaxed) >= 3000)
        TraceOldestMove(SteadyMs());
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
void ReclassifySlotEntitiesLocked(MoveCoalesceSlot *slot, uint64_t viewer) {
    if (!slot || slot->by_entity.empty())
        return;
    const bool layers_on = AoiV2Layers();
    const float near_m = static_cast<float>(AoiV2NearMeters());
    for (const auto &kv : slot->by_entity) {
        const auto &ent = kv.second.entity();
        const int layer = slot->viewer_pose.ClassifyEntityLayer(
            viewer, kv.first, ent.has_position(), ent.position().x(), ent.position().z(),
            layers_on, near_m, nullptr);
        slot->ledger.UpdateEntityLayer(kv.first, layer);
    }
}

int MoveLayer(MoveCoalesceSlot *slot, uint64_t viewer, const game::AoiEvent &ev) {
    const auto &ent = ev.entity();
    if (viewer != 0 && ent.player_id() == viewer && ent.has_position()) {
        AoiViewerPoseUpdate self_u;
        self_u.source = AoiViewerPoseSource::SelfAoi;
        self_u.state_seq = ent.state_seq();
        self_u.x = ent.position().x();
        self_u.z = ent.position().z();
        if (slot->viewer_pose.ApplyAuthoritativePose(self_u, slot->viewer_pose.generation))
            aoi_layer_metrics::NotePoseUpdate(AoiViewerPoseSource::SelfAoi);
        aoi_layer_metrics::NoteClassify(AoiLayerDecision::Self);
        return 1;
    }
    AoiLayerDecision decision = AoiLayerDecision::Near;
    const int layer = slot->viewer_pose.ClassifyEntityLayer(
        viewer, ent.player_id(), ent.has_position(), ent.position().x(), ent.position().z(),
        AoiV2Layers(), static_cast<float>(AoiV2NearMeters()), &decision);
    aoi_layer_metrics::NoteClassify(decision);
    return layer;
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
static std::shared_ptr<MoveCoalesceSlot> FindMoveSlot(uint64_t conn_id) {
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

/** 接收 TcpReplySink 提取的服务端权威坐标回包，更新观察者位置并按需重算待发实体的近/远层。 */
void ApplyAuthorityPoseUpdate(uint64_t conn_id, const AoiViewerPoseUpdate &update) {
    if (conn_id == 0)
        return;
    uint64_t viewer = 0;
    uint64_t generation = 0;
    {
        std::shared_lock<std::shared_mutex> blk(g_bind_mu);
        auto bit = g_conn_bind.find(conn_id);
        if (bit == g_conn_bind.end() || bit->second.player_id == 0)
            return;
        viewer = bit->second.player_id;
        generation = bit->second.generation;
    }
    std::shared_ptr<MoveCoalesceSlot> slot =
        update.clear_only ? FindMoveSlot(conn_id) : GetOrCreateMoveSlot(conn_id);
    if (!slot)
        return;
    std::lock_guard<std::mutex> lk(slot->mu);
    float moved_d2 = 0.0f;
    if (!slot->viewer_pose.ApplyAuthoritativePose(update, generation, &moved_d2)) {
        aoi_layer_metrics::NotePoseRejected();
        return;
    }
    aoi_layer_metrics::NotePoseUpdate(update.source);
    // 首次建立坐标、清除坐标或观察者移动 >= 1m 时刷新当前槽内待发实体的近/远分层。
    if (update.clear_only || moved_d2 < 0.0f || moved_d2 >= 1.0f)
        ReclassifySlotEntitiesLocked(slot.get(), viewer);
}

void OnConnMapRouteChanged(uint64_t conn_id, uint64_t map_instance_id, uint64_t route_version) {
    if (conn_id == 0 || map_instance_id == 0)
        return;
    uint64_t viewer = 0;
    {
        std::shared_lock<std::shared_mutex> blk(g_bind_mu);
        auto bit = g_conn_bind.find(conn_id);
        if (bit != g_conn_bind.end())
            viewer = bit->second.player_id;
    }
    std::shared_ptr<MoveCoalesceSlot> slot = FindMoveSlot(conn_id);
    if (!slot)
        return;
    std::lock_guard<std::mutex> lk(slot->mu);
    if (slot->viewer_pose.ApplyRouteSwitch(map_instance_id, route_version)) {
        aoi_layer_metrics::NotePoseUpdate(AoiViewerPoseSource::RouteSwitch);
        ReclassifySlotEntitiesLocked(slot.get(), viewer);
    }
}

void ResetMoveSlotForBind(uint64_t conn_id, uint64_t generation) {
    std::shared_ptr<MoveCoalesceSlot> slot = FindMoveSlot(conn_id);
    if (!slot)
        return;
    std::lock_guard<std::mutex> lk(slot->mu);
    slot->viewer_pose.ResetForConnection(generation);
}

/// 静态初始化注册器：向 outbox / aoi / dispatch 模块反向注入丢弃、预算与权威坐标观察回调。
struct RegisterMoveDiscard {
    RegisterMoveDiscard() {
        ControlResponseOutbox::SetPendingMoveDiscard(&DiscardCoalescedAoiMoves);
        AoiSetControlBudgetFn(&NoteControlBudget);
        SetAuthorityPoseObserver(&ApplyAuthorityPoseUpdate);
    }
};
RegisterMoveDiscard g_register_move_discard;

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

// ===========================================================================
// 纯移动合帧入口（OfferCoalescedMove）与紧急 AOI 去重立墓碑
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
bool OfferCoalescedMove(const std::shared_ptr<TcpConnection> &c, const std::string &frame,
                        bool *batchable) {
    if (batchable)
        *batchable = false;
    if (!c || !c->loop() || frame.empty())
        return false;
    std::string buf = frame;
    std::string payload;
    if (gameproto::DecodeOneFrame(&buf, &payload) != gameproto::FrameDecodeResult::Complete)
        return false;
    game::GameResponse gr;
    if (!gr.ParseFromString(payload))
        return false;
    if (batchable && buf.empty() && frame.size() <= 512)
        *batchable = reply_traffic::CanBatch(gr);
    if (!IsMoveOnlyAoi(gr))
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
        // 最后一个待发实体被 ENTER/LEAVE 清除后，可能再也没有写完成回调。
        ObservePendingMoves(*slot, live->id(), now);
    }
    FilterQueuedAoiEntities(live.get(), ids);
}

std::unordered_set<uint64_t>
    g_authoritative_logout;  ///< 已完成权威 Logout 的 conn_id 集合（受 g_bind_mu 保护），防断线回调误写 DISCONNECTED
std::string g_gateway_id = "gw-0";            ///< 当前 Gateway 实例标识
std::atomic<bool> g_tcp_listening{false};     ///< 监听状态标志（供 HealthProbe 读取）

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

}  // namespace game_tcp_gateway_internal
