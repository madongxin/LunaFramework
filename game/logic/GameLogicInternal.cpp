/**
 * @file GameLogicInternal.cpp
 * @brief GameLogic 各翻译单元共用的辅助函数与 AOI 发布队列。
 * 从 GameLogic.cpp 匿名命名空间原样搬出；仅链接关系改为 gamelogic_internal。
 */
/**
 * @file GameLogic.cpp
 * @brief 玩法业务分发与内存态实现（Handle/Bind/AOI/资产同步）
 */

#include "GameLogic.h"
#include "TimeNow.h"

#include "AoiEvidence.h"
#include "AoiHoldGate.h"
#include "AoiPublishQueue.h"
#include "CombatWorld.h"
#include "CommandSpec.h"
#include "FormalMode.h"
#include "ForwardMetaContext.h"
#include "FriendService.h"
#include "LogicMetrics.h"
#include "PacketTiming.h"
#include "MapCatalog.h"
#include "MapInstanceRegistry.h"
#include "MapPlacement.h"
#include "MapRuntime.h"
#include "MoveSendConfig.h"
#include "PublicError.h"
#include "SceneKind.h"

#include "MapLineView.h"
#include "PlacementAuthority.h"
#include "PlacementStore.h"
#include "PushReplayStore.h"
#include "SessionStore.h"
#include "AoiRecipientGate.h"
#include "BrpcGameDbRepository.h"
#include "GameLogicPush.h"
#include "GameLogicServiceImpl.h"
#include "GatewayPushClient.h"
#include "OpsMetrics.h"
#include "RpcOffloadPool.h"
#include "SessionRpcClient.h"
#include "session.pb.h"
#include "ConnectionPool.h"
#include "GameDbAssetStore.h"
#include "MailService.h"
#include "PlayerAccountStore.h"
#include "PlayerItemPersistQueue.h"
#include "PlayerItemStore.h"
#include "PlayerProfileStore.h"

#include "Logging.h"
#include "SocialText.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "GameLogicEnvConfig.h"
#include "SessionTimingConfig.h"

#include "GameLogicInternal.h"

namespace gamelogic_internal {

int64_t NowMs() { return SteadyNowMs(); }

// 1002 进图出生点用客户端面板上的坐标。不改地图文件，避免地形哈希和客户端对不上。

bool FetchAuthorityPlacement(uint64_t map_instance_id, PlacementRecord *out, std::string *err) {
    if (!out || map_instance_id == 0) {
        if (err)
            *err = "ERR_INVALID_MAP";
        return false;
    }
    if (PlacementStore::Instance().Available() &&
        PlacementStore::Instance().Get(map_instance_id, out)) {
        if (out->state == PlacementState::Closed) {
            MapRuntime::Instance().Unload(map_instance_id);
            combat::CombatWorld::Instance().UnloadMap(map_instance_id);
            if (err)
                *err = IsDungeonKind(out->kind) ? "ERR_DUNGEON_NOT_FOUND" : "ERR_MAP_NOT_READY";
            return false;
        }
        return true;
    }
    if (SessionRpcClient::Instance().ready()) {
        sess::GetPlacementResponse grsp;
        if (SessionRpcClient::Instance().GetPlacement(map_instance_id, &grsp) && grsp.ok() &&
            grsp.has_placement()) {
            const auto &p = grsp.placement();
            out->realm_id = p.realm_id();
            out->map_template_id = p.map_template_id();
            out->map_instance_id = p.map_instance_id();
            out->owner_logic_server_id = p.owner_logic_server_id();
            out->owner_epoch = p.owner_epoch();
            out->route_version = p.route_version();
            out->state = PlacementStore::StateFromString(p.state());
            out->updated_at = p.updated_at();
            out->lease_until = p.lease_until();
            out->kind = p.kind();
            if (out->state == PlacementState::Closed) {
                MapRuntime::Instance().Unload(map_instance_id);
                combat::CombatWorld::Instance().UnloadMap(map_instance_id);
                if (err)
                    *err = IsDungeonKind(out->kind) ? "ERR_DUNGEON_NOT_FOUND" : "ERR_MAP_NOT_READY";
                return false;
            }
            return true;
        }
    }
    if (err)
        *err = "ERR_PLACEMENT_NOT_FOUND";
    return false;
}

bool ValidateLocalAuthorityWrite(const PlacementRecord &auth, uint64_t req_epoch,
                                 uint64_t req_route_ver, std::string *err_code,
                                 bool require_complete_fence) {
    return ValidateAuthorityWrite(auth, req_epoch, req_route_ver,
                                  MapInstanceRegistry::Instance().local_instance_id(), err_code, 0,
                                  require_complete_fence);
}

void FillEntitySnapshot(const MapEntity &e, game::EntitySnapshot *out) {
    if (!out)
        return;
    out->set_player_id(e.player_id);
    out->set_player_name(e.player_name);
    out->mutable_position()->set_x(e.x);
    out->mutable_position()->set_y(e.y);
    out->mutable_position()->set_z(e.z);
    out->set_yaw(e.yaw);
    out->set_hp(e.hp);
    out->set_max_hp(e.max_hp);
    out->set_state_seq(e.state_seq);
    if (AoiExtrapolateEnabled()) {
        out->set_vx(e.vx);
        out->set_vz(e.vz);
        out->set_move_start_ms(e.move_start_ms);
    }
}

void FillMoveSnapshot(const MapEntity &e, game::EntitySnapshot *out) {
    if (!out)
        return;
    out->set_player_id(e.player_id);
    out->set_player_name(e.player_name);
    out->mutable_position()->set_x(e.x);
    out->mutable_position()->set_y(e.y);
    out->mutable_position()->set_z(e.z);
    out->set_yaw(e.yaw);
    out->set_hp(e.hp);
    out->set_max_hp(e.max_hp);
    out->set_state_seq(e.state_seq);
    if (AoiExtrapolateEnabled()) {
        out->set_vx(e.vx);
        out->set_vz(e.vz);
        out->set_move_start_ms(e.move_start_ms);
    }
}

struct AoiHeldItem {
    uint64_t map_instance_id = 0;
    AoiRecipientEvent event;
};
AoiHoldGate<AoiHeldItem> g_aoi_hold;
struct AoiLane {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<AoiPushBatch> q;
    std::thread worker;
    std::atomic<bool> stop{false};

    ~AoiLane() {
        if (!worker.joinable())
            return;
        {
            std::lock_guard<std::mutex> lk(mu);
            stop.store(true, std::memory_order_release);
            // 进程静态析构兜底：丢弃未发批次避免在退出期访问已析构单例，再回收线程。
            q.clear();
        }
        cv.notify_all();
        worker.join();
    }
};
// 声明在 g_aoi_lanes 之前，确保静态析构时先收回线程再销毁原子标志与计数。
std::atomic<bool> g_aoi_stop{false};
std::atomic<int64_t> g_aoi_queued{0};
std::once_flag g_aoi_start_once;
std::vector<std::unique_ptr<AoiLane>> g_aoi_lanes;
constexpr size_t kAoiQueueCap = 64;
constexpr int64_t kAoiLaneHoldMs = 150;

void AoiLaneMain(AoiLane *lane);

void PublishAoiBatch(const AoiPushBatch &batch);

// 积压时对同一收件人+实体的 MOVE 按约 100ms 抽样（≥10 次/秒），保留递增 state_seq。
// 100ms 内的密采样只留最新；跨窗的样本都发出，避免长时间合并成一次大跳。
// ENTER/LEAVE 原样保留，并打断该实体的 MOVE 合并窗口。
// 600 同线压测：100ms 仍易打满出站；200ms 合并 Move，ENTER/LEAVE 仍原样保留。
constexpr int64_t kAoiMoveSampleMs = 200;

void SampleMoveEvents(std::vector<AoiRecipientEvent> *events) {
    if (!events || events->size() < 2)
        return;
    std::vector<AoiRecipientEvent> out;
    out.reserve(events->size());
    // recipient -> entity -> {out_index, last_kept_server_ms}
    std::unordered_map<uint64_t, std::unordered_map<uint64_t, std::pair<size_t, int64_t>>> move_at;
    for (auto &ev : *events) {
        const uint64_t ent = ev.snapshot.player_id;
        if (ev.op == 2) {
            const int64_t t = ev.snapshot.last_move_server_ms;
            auto rit = move_at.find(ev.recipient_id);
            if (rit != move_at.end()) {
                auto eit = rit->second.find(ent);
                if (eit != rit->second.end()) {
                    const int64_t prev_t = eit->second.second;
                    if (t > 0 && prev_t > 0 && (t - prev_t) < kAoiMoveSampleMs) {
                        // state_seq 变小的帧客户端会整条丢掉，人就停在上一帧。
                        if (ev.snapshot.state_seq >= out[eit->second.first].snapshot.state_seq) {
                            out[eit->second.first] = std::move(ev);
                            eit->second.second = t;
                        }
                        continue;
                    }
                }
            }
            move_at[ev.recipient_id][ent] = {out.size(), t};
            out.push_back(std::move(ev));
        } else {
            auto rit = move_at.find(ev.recipient_id);
            if (rit != move_at.end())
                rit->second.erase(ent);
            out.push_back(std::move(ev));
        }
    }
    *events = std::move(out);
}

void PublishTaken(std::vector<AoiPushBatch> taken) {
    if (taken.empty())
        return;
    if (taken.size() == 1) {
        PublishAoiBatch(taken[0]);
        return;
    }
    std::unordered_map<uint64_t, AoiPushBatch> merged;
    for (auto &b : taken) {
        auto &dst = merged[b.map_instance_id];
        dst.map_instance_id = b.map_instance_id;
        dst.events.insert(dst.events.end(), std::make_move_iterator(b.events.begin()),
                          std::make_move_iterator(b.events.end()));
    }
    for (auto &kv : merged)
        PublishAoiBatch(kv.second);
}

void AoiLaneMain(AoiLane *lane) {
    for (;;) {
        std::vector<AoiPushBatch> taken;
        {
            std::unique_lock<std::mutex> lk(lane->mu);
            lane->cv.wait(lk, [&] {
                return lane->stop.load(std::memory_order_acquire) ||
                       g_aoi_stop.load(std::memory_order_acquire) || !lane->q.empty();
            });
            if (lane->q.empty())
                return;
            const int64_t queued_at = lane->q.front().enqueued_ms;
            const bool stop = lane->stop.load(std::memory_order_acquire) ||
                              g_aoi_stop.load(std::memory_order_acquire);
            bool reliable = false;
            for (const auto &b : lane->q) {
                if (!AoiBatchIsMoveOnly(b)) {
                    reliable = true;
                    break;
                }
            }
            if (!stop && !reliable && queued_at > 0) {
                const auto ready = std::chrono::steady_clock::time_point(
                    std::chrono::milliseconds(queued_at + kAoiLaneHoldMs));
                lane->cv.wait_until(lk, ready, [&] {
                    if (lane->stop.load(std::memory_order_acquire) ||
                        g_aoi_stop.load(std::memory_order_acquire) || lane->q.empty())
                        return true;
                    for (const auto &b : lane->q) {
                        if (!AoiBatchIsMoveOnly(b))
                            return true;
                    }
                    return NowMs() >= queued_at + kAoiLaneHoldMs;
                });
            }
            if (lane->q.empty())
                return;
            const int64_t oldest =
                lane->q.front().enqueued_ms > 0 ? NowMs() - lane->q.front().enqueued_ms : 0;
            taken.reserve(lane->q.size());
            while (!lane->q.empty()) {
                taken.push_back(std::move(lane->q.front()));
                lane->q.pop_front();
            }
            g_aoi_queued.fetch_sub(static_cast<int64_t>(taken.size()), std::memory_order_relaxed);
            OpsMetrics::Instance().SetAoiPushBacklog(g_aoi_queued.load(std::memory_order_relaxed));
            OpsMetrics::Instance().SetAoiWorkerInflight(static_cast<int64_t>(taken.size()));
            OpsMetrics::Instance().SetAoiBatchOldestAgeMs(oldest);
        }
        PublishTaken(std::move(taken));
        OpsMetrics::Instance().SetAoiWorkerInflight(0);
        OpsMetrics::Instance().SetAoiBatchOldestAgeMs(0);
    }
}

void EnsureAoiWorker() {
    std::call_once(g_aoi_start_once, [] {
        unsigned hc = std::thread::hardware_concurrency();
        if (hc < 4)
            hc = 4;
        g_aoi_lanes.reserve(hc);
        for (unsigned i = 0; i < hc; ++i)
            g_aoi_lanes.push_back(std::make_unique<AoiLane>());
        for (auto &lane : g_aoi_lanes)
            lane->worker = std::thread(AoiLaneMain, lane.get());
        OpsMetrics::Instance().SetAoiWorkerThreads(static_cast<int64_t>(g_aoi_lanes.size()));
    });
}

void EnqueueAoi(AoiPushBatch batch) {
    if (batch.events.empty())
        return;
    if (g_aoi_stop.load(std::memory_order_acquire))
        return;
    EnsureAoiWorker();
    if (g_aoi_lanes.empty())
        return;
    const size_t lane_i =
        static_cast<size_t>(batch.map_instance_id % static_cast<uint64_t>(g_aoi_lanes.size()));
    AoiLane *lane = g_aoi_lanes[lane_i].get();
    {
        std::lock_guard<std::mutex> lk(lane->mu);
        batch.enqueued_ms = NowMs();
        const size_t before = lane->q.size();
        lane->q.push_back(std::move(batch));
        const size_t shed = ShedAoiMoveBatches(&lane->q, kAoiQueueCap);
        if (shed != 0)
            OpsMetrics::Instance().AddAoiMoveShed(static_cast<uint64_t>(shed));
        const size_t after = lane->q.size();
        g_aoi_queued.fetch_add(static_cast<int64_t>(after) - static_cast<int64_t>(before),
                               std::memory_order_relaxed);
        OpsMetrics::Instance().SetAoiPushBacklog(g_aoi_queued.load(std::memory_order_relaxed));
    }
    lane->cv.notify_one();
}

void StopAoiWorker() {
    g_aoi_stop.store(true, std::memory_order_release);
    for (auto &lane : g_aoi_lanes) {
        {
            std::lock_guard<std::mutex> lk(lane->mu);
            lane->stop.store(true, std::memory_order_release);
        }
        lane->cv.notify_all();
    }
    for (auto &lane : g_aoi_lanes) {
        if (lane->worker.joinable())
            lane->worker.join();
    }
}

void PublishAoiBatch(const AoiPushBatch &batch) {
    if (batch.events.empty())
        return;
    AoiPushBatch live;
    live.map_instance_id = batch.map_instance_id;
    for (const auto &ev : batch.events) {
        AoiHeldItem item;
        item.map_instance_id = batch.map_instance_id;
        item.event = ev;
        if (!g_aoi_hold.Admit(ev.recipient_id, item))
            live.events.push_back(ev);
    }
    if (live.events.empty())
        return;
    SampleMoveEvents(&live.events);
    const int64_t emit_ms = NowMs();
    std::unordered_map<uint64_t, game::AoiDelta> by_player;
    std::unordered_map<uint64_t, std::pair<std::string, std::string>> route;
    for (const auto &ev : live.events) {
        if (!AoiRecipientGate::Instance().Allowed(ev.recipient_id))
            continue;
        auto &delta = by_player[ev.recipient_id];
        delta.set_map_instance_id(live.map_instance_id);
        auto *pe = delta.add_events();
        pe->set_op(ev.op);
        if (ev.op == 2)
            FillMoveSnapshot(ev.snapshot, pe->mutable_entity());
        else
            FillEntitySnapshot(ev.snapshot, pe->mutable_entity());
        const int64_t t =
            ev.snapshot.last_move_server_ms > 0 ? ev.snapshot.last_move_server_ms : emit_ms;
        pe->set_server_time_ms(t);
        if (route[ev.recipient_id].first.empty())
            route[ev.recipient_id] = {ev.gateway_instance_id, ev.session_id};
    }
    std::vector<GameLogicPush::GatewayPushItem> items;
    items.reserve(by_player.size());
    struct ElNote {
        uint64_t viewer = 0;
        uint64_t subject = 0;
        int op = 0;
        uint64_t version = 0;
    };
    std::vector<ElNote> el_notes;
    for (const auto &ev : live.events) {
        if (ev.op == 1 || ev.op == 3)
            el_notes.push_back(
                ElNote{ev.recipient_id, ev.snapshot.player_id, ev.op, ev.notify_version});
    }
    for (auto &kv : by_player) {
        bool has_el = false;
        bool has_move = false;
        for (const auto &e : kv.second.events()) {
            if (e.op() == 2)
                has_move = true;
            else
                has_el = true;
        }
        game::GameResponse notify;
        notify.set_ok(true);
        notify.set_message("aoi");
        *notify.mutable_aoi_delta() = kv.second;
        GameLogicPush::GatewayPushItem item;
        if (!notify.SerializeToString(&item.payload)) {
            LOG_WARN << "PublishAoiBatch serialize failed player=" << kv.first;
            continue;
        }
        const auto &rt = route[kv.first];
        item.gateway_instance_id = rt.first;
        item.player_id = kv.first;
        item.session_id = rt.second;
        item.message_type = "aoi.delta.v1";
        // 纯移动不占可靠序号。只有进入、离开或其它状态变更才写入回放列表。
        item.reliable = has_el;
        item.coalescable = has_move && !has_el;
        items.push_back(std::move(item));
    }
    if (!items.empty()) {
        std::unordered_map<uint64_t, bool> written;
        GameLogicPush::PushGrouped(std::move(items), &written);
        for (const auto &note : el_notes) {
            bool ok = false;
            auto it = written.find(note.viewer);
            if (it != written.end())
                ok = it->second;
            MapRuntime::Instance().NoteAoiWrite(note.viewer, note.subject, note.op, ok,
                                                note.version);
        }
    }
}

}  // namespace gamelogic_internal

using gamelogic_internal::AoiHeldItem;
using gamelogic_internal::EnqueueAoi;
using gamelogic_internal::StopAoiWorker;
using gamelogic_internal::g_aoi_hold;

/** 锁外投递 AOI 发布队列；持 MapRuntime 锁时禁止调用。 */
void GameLogic::EmitAoi(const AoiPushBatch &batch) { EnqueueAoi(batch); }

void GameLogic::StopAoiPublisher() { StopAoiWorker(); }

void GameLogic::SetAoiHold(uint64_t player_id, bool hold) {
    if (player_id == 0)
        return;
    if (hold) {
        g_aoi_hold.Hold(player_id);
        return;
    }
    g_aoi_hold.Release(player_id, [](std::vector<AoiHeldItem> items) {
        if (items.empty())
            return;
        AoiPushBatch flushed;
        for (auto &item : items) {
            flushed.map_instance_id = item.map_instance_id;
            flushed.events.push_back(std::move(item.event));
        }
        EnqueueAoi(std::move(flushed));
    });
}
