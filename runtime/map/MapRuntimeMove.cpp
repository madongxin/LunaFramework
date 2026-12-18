/**
 * @file MapRuntimeMove.cpp
 * @brief MapRuntime::Move 与 AllowMoveAoi
 */

#include "MapRuntime.h"
#include "MapRuntimeInternal.h"

#include "AoiEvidence.h"
#include "AoiVelocityMetrics.h"
#include "AoiVelocityPolicy.h"
#include "AoiFanoutV2.h"
#include "AoiLeaveReason.h"
#include "AoiMembership.h"
#include "Logging.h"
#include "MoveSendConfig.h"
#include "MoveExperiments.h"
#include "OpsMetrics.h"
#include "ServerStats.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace map_runtime_internal;

namespace {

std::pair<float, float> ClampPredToAuth(const MapEntity &subject, float px, float pz, float from_x,
                                        float from_z) {
    const float ax = subject.x - from_x;
    const float az = subject.z - from_z;
    const float ad2 = ax * ax + az * az;
    if (!(ad2 > 1e-8f))
        return {subject.x, subject.z};
    const float mx = px - from_x;
    const float mz = pz - from_z;
    if (mx * ax + mz * az >= ad2)
        return {subject.x, subject.z};
    return {px, pz};
}

float PickMoveDt(const MapEntity &e, int64_t t1, int64_t client_time_ms) {
    float dt_server = 0.f;
    if (e.last_move_server_ms > 0 && t1 > e.last_move_server_ms)
        dt_server = static_cast<float>(t1 - e.last_move_server_ms) / 1000.f;
    float dt_client = 0.f;
    if (client_time_ms > 0 && e.last_client_time_ms > 0 && client_time_ms > e.last_client_time_ms)
        dt_client = static_cast<float>(client_time_ms - e.last_client_time_ms) / 1000.f;
    // 有客户端时间就用客户端时间。两边都没有历史时，不能套 1 秒：稀疏巡逻的第一段是 10 到 30 秒的路点，
    // 收成 1 秒后身体很快走完就停，客户端还要等整段结束才发下一点。
    float dt = dt_client > 0.f ? dt_client : dt_server;
    if (!(dt > 0.f))
        dt = 30.f;
    return dt;
}

}  // namespace

bool MapRuntime::AllowMoveAoiByExtrapolation(InstanceState *st, const MapEntity &watcher,
                                             MapEntity &subject, int64_t now_ms, float dist2) {
    constexpr float kNearM = 16.f;
    const bool far = !(dist2 < kNearM * kNearM);
    auto &rec = st->move_notify_ms[watcher.player_id][subject.player_id];
    // C1g：now 不得早于 last_present_ms。呈现推进后若仍塞进更旧的 Move 时间戳，
    // 会把「已积分的 aoi」和「过早的 pred」比出假 drifted，并回拨呈现时钟。
    int64_t now = now_ms > 0 ? now_ms : 1;
    if (subject.last_present_ms > 0 && now < subject.last_present_ms)
        now = subject.last_present_ms;
    // C1：记录与误差一律用呈现坐标（EmitTo 实际发出的点），禁止用权威点算 pred 再和权威比。
    // C1d：Move 插缝时 aoi 可能尚未 Advance；误差用「积分到 now 的 live 呈现」比 pred。
    // C1e：live/pred 都钳到权威点，避免到点前 pred 穿模。
    // C1f：禁止对 pred/live 墙钟做 2s 封顶——外推安静超过 2s（关键帧前）会系统性假 drifted，
    // keyframe 永远到不了（905 上 keyframe=0 的直接原因）。
    const float base_x = subject.PresentedX();
    const float base_z = subject.PresentedZ();
    float cur_x = base_x;
    float cur_z = base_z;
    if (subject.last_present_ms > 0 && now > subject.last_present_ms) {
        const float pdt = static_cast<float>(now - subject.last_present_ms) / 1000.f;
        if (std::fabs(subject.vx) > 0.05f || std::fabs(subject.vz) > 0.05f) {
            auto live = ClampPredToAuth(subject, base_x + subject.vx * pdt,
                                        base_z + subject.vz * pdt, base_x, base_z);
            cur_x = live.first;
            cur_z = live.second;
        }
    }
    const bool moving = std::fabs(subject.vx) > 0.05f || std::fabs(subject.vz) > 0.05f;
    bool vel_changed = true;
    bool drifted = false;
    bool keyframe = false;
    bool arrival_stop = false;
    const char *reason = "first";
    if (rec.has) {
        vel_changed =
            std::fabs(rec.vx - subject.vx) > 0.05f || std::fabs(rec.vz - subject.vz) > 0.05f;
        const bool was_moving = std::fabs(rec.vx) > 0.05f || std::fabs(rec.vz) > 0.05f;
        arrival_stop = was_moving && !moving;
        const float elapsed = static_cast<float>(now - rec.ms) / 1000.f;
        float pred_x = rec.x + rec.vx * elapsed;
        float pred_z = rec.z + rec.vz * elapsed;
        auto pred = ClampPredToAuth(subject, pred_x, pred_z, rec.x, rec.z);
        pred_x = pred.first;
        pred_z = pred.second;
        const float ex = pred_x - cur_x;
        const float ez = pred_z - cur_z;
        const float err_cm = std::sqrt(ex * ex + ez * ez) * 100.f;
        drifted = err_cm > static_cast<float>(ExtrapErrorCm());
        const int64_t age = now - rec.ms;
        const int64_t key_ms = far ? ExtrapFarKeyframeMs() : ExtrapKeyframeMs();
        keyframe = moving && age >= key_ms;
        // 旧的 vel_changed 统计也包含被漂移或关键帧保护的更新，不能都算作可节省量。
        if (vel_changed && moving) {
            using aoi::VelocityTrigger;
            const auto trigger = aoi::ClassifyVelocity(rec.vx, rec.vz, subject.vx, subject.vz,
                                                       was_moving, far, keyframe, drifted, age, err_cm);
            auto &count = trigger == VelocityTrigger::Start ? aoi_velocity::start :
                          trigger == VelocityTrigger::Speed ? aoi_velocity::speed :
                          trigger == VelocityTrigger::Turn ? aoi_velocity::turn :
                          trigger == VelocityTrigger::ProtectedTurn ? aoi_velocity::protected_turn :
                                                                     aoi_velocity::candidate;
            count.fetch_add(1, std::memory_order_relaxed);
            // 不前移 rec 的时间和速度基准。下一拍仍对比上次真正发布的速度，
            // 连续微调不能刷新 150ms 窗口。权威移动与发给移动者的确认照旧。
            if (trigger == VelocityTrigger::Candidate &&
                aoi::DeferFarTurn(trigger, dist2, AoiV2NearMeters(), move_experiment::FarTurn())) {
                aoi_velocity::deferred.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }
        if (!vel_changed && !drifted && !keyframe && !arrival_stop) {
            ServerStats::aoi_move_rate_limited.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (keyframe && !vel_changed && !drifted && !arrival_stop)
            ServerStats::aoi_keyframe.fetch_add(1, std::memory_order_relaxed);
        NoteMoveInterval(age);
        if (arrival_stop)
            reason = "arrival_stop";
        else if (vel_changed)
            reason = "vel_changed";
        else if (drifted)
            reason = "drifted";
        else if (keyframe)
            reason = "keyframe";
        else
            reason = "interval";
    }
    // reason 下标：0 first 1 vel_changed 2 drifted 3 keyframe 4 arrival_stop 5 interval
    int ri = 0;
    if (std::strcmp(reason, "vel_changed") == 0)
        ri = 1;
    else if (std::strcmp(reason, "drifted") == 0)
        ri = 2;
    else if (std::strcmp(reason, "keyframe") == 0)
        ri = 3;
    else if (std::strcmp(reason, "arrival_stop") == 0)
        ri = 4;
    else if (std::strcmp(reason, "interval") == 0)
        ri = 5;
    ServerStats::aoi_move_emit_reason[ri].fetch_add(1, std::memory_order_relaxed);
    // emit 前把 aoi 追到 live，避免发出过期点却把 last_present 打到 now。
    if (subject.aoi_live &&
        ((cur_x - base_x) * (cur_x - base_x) + (cur_z - base_z) * (cur_z - base_z) > 1e-6f)) {
        RemoveFromCell(st, subject);
        subject.aoi_x = cur_x;
        subject.aoi_z = cur_z;
        PlaceInCell(st, subject);
    }
    rec.ms = now;
    rec.x = cur_x;
    rec.z = cur_z;
    rec.vx = subject.vx;
    rec.vz = subject.vz;
    rec.move_start_ms = subject.move_start_ms;
    rec.has = true;
    // C1c：emit 快照与呈现积分共用同一墙钟。
    subject.last_present_ms = now;
    return true;
}

bool MapRuntime::AllowMoveAoiByInterval(MapEntity &subject, InstanceState::MoveNotify &rec,
                                        int64_t now, float dist2) {
    int64_t gate = 180;
    if (AoiV2Layers()) {
        const float near_m = static_cast<float>(AoiV2NearMeters());
        if (dist2 > near_m * near_m)
            gate = AoiV2FarIntervalMs();
    }
    const float moved_dx = subject.PresentedX() - rec.x;
    const float moved_dz = subject.PresentedZ() - rec.z;
    const bool moved = !rec.has || (moved_dx * moved_dx + moved_dz * moved_dz) > 1e-4f;
    if (!moved) {
        ServerStats::aoi_move_rate_limited.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (rec.has && rec.ms > 0 && now - rec.ms < gate) {
        ServerStats::aoi_move_rate_limited.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (rec.has && rec.ms > 0)
        NoteMoveInterval(now - rec.ms);
    rec.ms = now;
    rec.x = subject.PresentedX();
    rec.z = subject.PresentedZ();
    rec.has = true;
    subject.last_present_ms = now;
    return true;
}

bool MapRuntime::AllowMoveAoi(InstanceState *st, const MapEntity &watcher, MapEntity &subject,
                              int64_t now_ms) {
    if (!st || watcher.player_id == 0 || subject.player_id == 0)
        return false;
    // 距离用正在显示的位置。权威坐标已经落到路点时，人还在半路上，不能按终点把近处收成远层。
    const float dx = watcher.PresentedX() - subject.PresentedX();
    const float dz = watcher.PresentedZ() - subject.PresentedZ();
    const float dist2 = dx * dx + dz * dz;
    if (AoiExtrapolateEnabled())
        return AllowMoveAoiByExtrapolation(st, watcher, subject, now_ms, dist2);
    auto &rec = st->move_notify_ms[watcher.player_id][subject.player_id];
    int64_t now = now_ms > 0 ? now_ms : 1;
    if (subject.last_present_ms > 0 && now < subject.last_present_ms)
        now = subject.last_present_ms;
    return AllowMoveAoiByInterval(subject, rec, now, dist2);
}

MapMoveReject MapRuntime::ResolveMoveDestination(InstanceState *st, MapEntity &e, float x, float y,
                                                 float z, float yaw, bool ignore_speed, int64_t t1,
                                                 int64_t client_time_ms, MoveWork *work,
                                                 std::string *err_code) {
    auto fail = [&](MapMoveReject r, const char *code) {
        if (err_code)
            *err_code = code;
        return r;
    };
    // 贴着 Y 盒底的是被确认过的坠落，不是地表。先抬回出生高度，拒绝回包才不会停在盒子底。
    if (e.y <= st->data->bounds_min().y + 2.f)
        e.y = st->data->default_spawn().position.y;
    float use_y = y;
    if (!st->data->InBounds(x, use_y, z)) {
        if (st->data->InBounds(x, e.y, z))
            use_y = e.y;
        else
            return fail(MapMoveReject::OutOfBounds, "ERR_OUT_OF_BOUNDS");
    }
    float want_x = x, want_y = use_y, want_z = z;
    // 几乎没有水平位移时，不允许把高度掉下去。沿路走可以按坡度下降。
    if (!ignore_speed) {
        const float hx = want_x - e.x;
        const float hz = want_z - e.z;
        const float horiz = std::sqrt(hx * hx + hz * hz);
        const float max_drop = horiz < 0.5f ? 0.4f : horiz + 0.5f;
        if (want_y < e.y - max_drop)
            want_y = e.y - max_drop;
    }
    const float dx = want_x - e.x, dy = want_y - e.y, dz = want_z - e.z;
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    // 统计：与权威坐标几乎重合的重复目标（含 2s 超时重发）。只计数，本轮不改发送路径。
    if (dist < 0.05f)
        AoiNoteDuplicateMoveTarget();
    work->dt = PickMoveDt(e, t1, client_time_ms);
    const float speed = e.move_speed > 0.f ? e.move_speed : 10.f;
    const bool within_speed = work->dt > 1e-4f && dist <= speed * work->dt + 1e-3f;
    const float max_dist = speed * work->dt * 1.25f + 0.5f;
    work->walked_slide = false;
    // 8 米以上是一整段路点。稀疏巡逻在上一段结束 50 毫秒后就发下一段终点，
    // 按这个时间差收成 1 米后，身体马上走完，客户端还要等 10 到 30 秒。
    // 整段照原样接受，呈现位置仍按 move_speed 走，不会瞬移。短步超速才缩短。
    work->route = dist >= 8.f;
    work->clamped = false;
    if (!ignore_speed && !work->route && !within_speed && dist > max_dist && dist > 1e-6f) {
        work->clamped = true;
        const float scale = max_dist / dist;
        want_x = e.x + dx * scale;
        want_y = e.y + dy * scale;
        want_z = e.z + dz * scale;
        if (!st->data->InBounds(want_x, want_y, want_z))
            return fail(MapMoveReject::TooFast, "ERR_MOVE_TOO_FAST");
        if (!st->data->IsWalkable(want_x, want_z)) {
            float sx = want_x, sz = want_z;
            if (!st->data->ClampOntoWalkable(e.x, e.z, want_x, want_z, &sx, &sz))
                return fail(MapMoveReject::TooFast, "ERR_MOVE_TOO_FAST");
            want_x = sx;
            want_z = sz;
            work->walked_slide = true;
        }
        ServerStats::move_speed_clamp.fetch_add(1, std::memory_order_relaxed);
    }
    if (work->walked_slide)
        ServerStats::move_walk_slide.fetch_add(1, std::memory_order_relaxed);

    work->want_x = want_x;
    work->want_y = want_y;
    work->want_z = want_z;
    work->yaw = yaw;
    work->t1 = t1;
    return MapMoveReject::Ok;
}

void MapRuntime::ApplyAcceptedMovePose(InstanceState *st, MapEntity &e, uint64_t client_seq,
                                       int64_t client_time_ms, MoveWork *work) {
    work->old_x = e.PresentedX();
    work->old_z = e.PresentedZ();
    st->data->WorldToAoiCell(work->old_x, work->old_z, &work->old_cx, &work->old_cz);
    const float step_dx = work->want_x - work->old_x;
    const float step_dz = work->want_z - work->old_z;
    work->step_dist = std::sqrt(step_dx * step_dx + step_dz * step_dz);
    // 不到半米直接落到目标格。再远的步子留在现在的格子，按 move_speed 走过去。
    // 以前 8 米才走，短步和被收短的步都会在 AOI 里瞬移一次然后站着。
    work->glide = work->step_dist >= 0.4f;
    if (work->glide)
        st->data->WorldToAoiCell(work->old_x, work->old_z, &work->new_cx, &work->new_cz);
    else
        st->data->WorldToAoiCell(work->want_x, work->want_z, &work->new_cx, &work->new_cz);
    RemoveFromCell(st, e);
    e.x = work->want_x;
    e.y = work->want_y;
    e.z = work->want_z;
    e.yaw = work->yaw;
    e.state_seq += 1;
    if (client_seq != 0)
        e.last_client_seq = client_seq;
    e.last_move_server_ms = work->t1;
    if (client_time_ms > 0)
        e.last_client_time_ms = client_time_ms;
    work->displaced = !(work->old_x == work->want_x && work->old_z == work->want_z);
    if (work->displaced)
        e.last_displace_ms = work->t1;
    if (!work->glide) {
        e.aoi_x = work->want_x;
        e.aoi_z = work->want_z;
        e.aoi_live = true;
        e.last_present_ms = work->t1;
    } else if (!e.aoi_live) {
        e.aoi_x = work->old_x;
        e.aoi_z = work->old_z;
        e.aoi_live = true;
        e.last_present_ms = work->t1;
    }
    float nvx = 0.f;
    float nvz = 0.f;
    if (work->displaced && work->step_dist > 1e-4f) {
        // 呈现速度封顶在 move_speed。收包间隔只有几十毫秒时，用它做分母会在一帧里走到终点。
        const float cap = e.move_speed > 0.f ? e.move_speed : 10.f;
        nvx = step_dx / work->step_dist * cap;
        nvz = step_dz / work->step_dist * cap;
    }
    const bool vel_changed = std::fabs(nvx - e.vx) > 0.05f || std::fabs(nvz - e.vz) > 0.05f;
    e.vx = nvx;
    e.vz = nvz;
    if (vel_changed || e.move_start_ms == 0)
        e.move_start_ms = work->t1;
    // 改速度或首次滑行：呈现积分从本拍起算。随后 AllowMoveAoi 成功还会再对齐一次。
    if (vel_changed || e.last_present_ms <= 0)
        e.last_present_ms = work->t1;
    PlaceInCell(st, e);
}

bool MapRuntime::EvaluateMembershipStable(InstanceState *st, MapEntity &e, uint64_t player_id,
                                          const MoveWork &work, std::vector<uint64_t> *neigh) {
    const bool same_cell = work.old_cx == work.new_cx && work.old_cz == work.new_cz;
    // 格子占用版本没变时，成员关系和上次算的一样。不用再扫邻居，Move 持锁是 O(1)。
    // 有人进出格子才会 ++cell_epoch，下一次再重算。
    bool membership_stable = false;
    auto self_vis = st->visible_targets.find(player_id);
    if (!AoiMembershipUnified() && same_cell && e.membership_epoch != 0 &&
        e.membership_epoch == st->cell_epoch && self_vis != st->visible_targets.end()) {
        membership_stable = true;
    } else if (!AoiMembershipUnified()) {
        *neigh = NeighborhoodIds(*st, e.PresentedX(), e.PresentedZ());
        membership_stable = same_cell &&
                            neigh->size() <= static_cast<size_t>(st->max_visible) + 1 &&
                            self_vis != st->visible_targets.end();
        if (membership_stable) {
            for (uint64_t pid : *neigh) {
                if (pid == player_id)
                    continue;
                if (self_vis->second.count(pid) == 0) {
                    membership_stable = false;
                    break;
                }
            }
            if (self_vis->second.size() + 1 != neigh->size())
                membership_stable = false;
        }
        if (membership_stable)
            e.membership_epoch = st->cell_epoch;
    }
    return membership_stable;
}

void MapRuntime::PublishMoveAoiEvents(InstanceState *st, MapEntity &e, uint64_t map_instance_id,
                                      uint64_t player_id, const MoveWork &work,
                                      bool membership_stable, const std::vector<uint64_t> &neigh,
                                      AoiPushBatch *pushes) {
    bool emitted_fast = false;
    if (!work.displaced) {
        // 坐标没变就不再给观察者发周期位置。自己的 Move 回包仍然带着权威坐标。
        ServerStats::aoi_stationary_skip.fetch_add(1, std::memory_order_relaxed);
        emitted_fast = true;
    }
    if (membership_stable && work.displaced) {
        auto wit = st->watchers.find(player_id);
        if (wit != st->watchers.end() && !wit->second.empty()) {
            emitted_fast = true;
            for (uint64_t vid : wit->second) {
                auto rit = st->entities.find(vid);
                if (rit == st->entities.end() || !rit->second.connected)
                    continue;
                if (!AllowMoveAoi(st, rit->second, e, work.t1))
                    continue;
                EmitTo(st, pushes, map_instance_id, rit->second, 2, e);
                ServerStats::aoi_move_events.fetch_add(1, std::memory_order_relaxed);
                ServerStats::aoi_fast_move.fetch_add(1, std::memory_order_relaxed);
                emitted_fast = true;
            }
        }
    }
    if (!AoiV2VisibleSet() && !emitted_fast) {
        std::vector<uint64_t> viewers = NeighborhoodIds(*st, work.old_x, work.old_z);
        viewers.insert(viewers.end(), neigh.begin(), neigh.end());
        auto wit = st->watchers.find(player_id);
        if (wit != st->watchers.end())
            viewers.insert(viewers.end(), wit->second.begin(), wit->second.end());
        viewers.push_back(player_id);
        RefreshViewers(st, viewers, player_id, 0, map_instance_id, pushes);
    }
    if (AoiV2VisibleSet() && work.displaced)
        SyncVisibleSubject(st, e, work.t1, map_instance_id, pushes);
}

MapMoveReject MapRuntime::Move(uint64_t map_instance_id, uint64_t player_id, float x, float y,
                               float z, float yaw, uint64_t client_seq, int64_t now_ms,
                               MapEntity *confirmed, AoiPushBatch *pushes, std::string *err_code,
                               bool ignore_speed, int64_t client_time_ms) {
    auto fail = [&](MapMoveReject r, const char *code) {
        if (err_code)
            *err_code = code;
        return r;
    };
    if (!Finite4(x, y, z, yaw))
        return fail(MapMoveReject::NotFinite, "ERR_INVALID_POSITION");
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto mit = maps_.find(map_instance_id);
        if (mit == maps_.end() || !mit->second)
            return fail(MapMoveReject::NotOnMap, "ERR_NOT_ON_MAP");
        st = mit->second;
    }
    auto inst = LockInst(st);
    if (st->unloaded)
        return fail(MapMoveReject::NotOnMap, "ERR_NOT_ON_MAP");
    auto eit = st->entities.find(player_id);
    if (eit == st->entities.end())
        return fail(MapMoveReject::NotOnMap, "ERR_NOT_ON_MAP");
    MapEntity &e = eit->second;
    if (!e.connected)
        return fail(MapMoveReject::Disconnected, "ERR_DISCONNECTED");
    if (client_seq != 0 && e.last_client_seq != 0 && client_seq <= e.last_client_seq) {
        const uint64_t expected_seq_min = e.last_client_seq;
        ServerStats::move_err_stale_seq.fetch_add(1, std::memory_order_relaxed);
        SetLogPlayer(player_id);
        SetLogErrorCode("ERR_STALE_SEQ");
        LOG_WARN << "ERR_STALE_SEQ expected_seq_min=" << expected_seq_min
                 << " received_seq=" << client_seq << " player_id=" << player_id;
        SetLogErrorCode("");
        return fail(MapMoveReject::StaleSeq, "ERR_STALE_SEQ");
    }
    if (!st->data)
        return fail(MapMoveReject::NotOnMap, "ERR_MAP_RUNTIME_NOT_READY");

    const int64_t t1 = now_ms > 0 ? now_ms : NowMs();
    MoveWork work;
    {
        const MapMoveReject r = ResolveMoveDestination(st.get(), e, x, y, z, yaw, ignore_speed, t1,
                                                       client_time_ms, &work, err_code);
        if (r != MapMoveReject::Ok)
            return r;
    }
    ApplyAcceptedMovePose(st.get(), e, client_seq, client_time_ms, &work);

    std::vector<uint64_t> neigh;
    const bool membership_stable = EvaluateMembershipStable(st.get(), e, player_id, work, &neigh);
    PublishMoveAoiEvents(st.get(), e, map_instance_id, player_id, work, membership_stable, neigh,
                         pushes);

    int watchers = 0;
    auto trace_wit = st->watchers.find(player_id);
    if (trace_wit != st->watchers.end())
        watchers = static_cast<int>(trace_wit->second.size());
    LogMoveTrace(work.displaced ? "accept" : "unchanged", e, work.old_x, work.old_z, work.step_dist,
                 work.dt, watchers, work.glide, work.route, work.clamped);
    if (confirmed)
        *confirmed = e;
    return MapMoveReject::Ok;
}
