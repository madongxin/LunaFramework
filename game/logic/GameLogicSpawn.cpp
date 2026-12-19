/**
 * @file GameLogicSpawn.cpp
 * @brief 入图落点、观察者出生点、全量快照响应和复活。
 */

#include "GameLogicInternal.h"
#include "BrpcGameDbRepository.h"
#include "CombatWorld.h"
#include "ForwardMetaContext.h"
#include "GameLogicServiceImpl.h"
#include "Logging.h"
#include "MapCatalog.h"
#include "MapInstanceRegistry.h"
#include "MapLineView.h"
#include "MapPlacement.h"
#include "MapRuntime.h"
#include "MapStaticData.h"
#include "PushReplayStore.h"
#include "SceneKind.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

void ApplyTemplateSpawn(uint64_t map_template_id, float *x, float *y, float *z) {
    if (map_template_id != 1002 || !x || !y || !z)
        return;
    *x = 179.30f;
    *y = -18.62f;
    *z = 324.20f;
}

// 观察者 819 每次进 1002 都落在 (160, 658)，不用上次安全点，断线重进也不留在原地。
bool PinObserverSpawn(uint64_t player_id, uint64_t map_template_id, float *x, float *y, float *z) {
    if (player_id != 819 || map_template_id != 1002)
        return false;
    if (x)
        *x = 160.f;
    if (y)
        *y = -18.62f;
    if (z)
        *z = 658.f;
    return true;
}

}  // namespace

bool GameLogic::EnterMapApplySpawn(const game::EnterMapReq &req, const MapPlacementRecord &place,
                                   const ForwardRouteMeta &meta_snap, bool have_meta,
                                   uint64_t route_ver,
                                   const std::shared_ptr<const MapStaticData> &static_data,
                                   const std::function<void()> &rollback_enter,
                                   game::EnterMapRsp *body, game::GameResponse *rsp,
                                   bool *finished) {
    if (finished)
        *finished = false;
    body->set_map_data_version(static_data->data_version());
    body->set_map_data_sha256(static_data->sha256());

    game::PlayerAttributes attrs;
    GetPlayerAttributes(req.player_id(), &attrs);
    const MapSpawnPoint &sp = static_data->default_spawn();
    float sx = sp.position.x, sy = sp.position.y, sz = sp.position.z, syaw = sp.yaw;
    std::string recovery = "SPAWN_FALLBACK";
    if (!PinObserverSpawn(req.player_id(), place.map_template_id, nullptr, nullptr, nullptr) &&
        (MapRuntime::Instance().HasPlayer(place.map_instance_id, req.player_id()) ||
         MapRuntime::Instance().PlayerMap(req.player_id()) == place.map_instance_id)) {
        MapEntity self_now;
        std::vector<MapEntity> aoi_now;
        uint64_t mid_now = 0;
        if (MapRuntime::Instance().SnapshotView(req.player_id(), &self_now, &aoi_now, &mid_now)) {
            if (!self_now.connected) {
                std::string gw, sid;
                GameLogicGetBoundMeta(req.player_id(), &gw, &sid, nullptr, nullptr);
                if (have_meta && !meta_snap.session_id.empty())
                    sid = meta_snap.session_id;
                AoiPushBatch pushes;
                if (MapRuntime::Instance().Reconnect(req.player_id(), gw, sid, &self_now, &aoi_now,
                                                     &pushes))
                    EmitAoi(pushes);
            }
            body->set_ok(true);
            body->set_message("entered");
            body->set_map_template_id(place.map_template_id);
            body->set_map_instance_id(place.map_instance_id);
            body->set_gamelogic_instance_id(MapInstanceRegistry::Instance().local_instance_id());
            body->set_owner_epoch(place.owner_epoch);
            body->set_route_version(route_ver);
            body->set_kind(place.kind.empty() ? "LEGACY_POOL" : place.kind);
            body->set_line_no(place.line_no);
            body->set_soft_cap(place.soft_cap);
            body->set_hard_cap(place.hard_cap);
            body->set_occupancy(PlacementStore::Instance().Occupancy(place.map_instance_id));
            if (body->kind() == "LINE")
                MapLineView::FillLines(req.realm_id(), place.map_template_id,
                                       body->mutable_lines());
            body->mutable_spawn_position()->set_x(self_now.x);
            body->mutable_spawn_position()->set_y(self_now.y);
            body->mutable_spawn_position()->set_z(self_now.z);
            body->set_spawn_yaw(self_now.yaw);
            body->set_map_data_version(static_data->data_version());
            body->set_map_data_sha256(static_data->sha256());
            FillEntitySnapshot(self_now, body->mutable_self());
            for (const auto &e : aoi_now)
                FillEntitySnapshot(e, body->add_aoi_snapshot());
            gamelogic_internal::AppendLiveMonstersToSnapshot(place.map_instance_id, place.map_template_id, static_data,
                                         body->mutable_aoi_snapshot());
            PlacementStore::Instance().ConfirmSlot(req.player_id(), place.map_instance_id);
            rsp->set_ok(true);
            rsp->set_message("entered");
            if (finished)
                *finished = true;
            return true;
        }
    }
    LastSafeMem cached;
    bool have_cached = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = last_safe_.find(req.player_id());
        if (it != last_safe_.end() && it->second.map_template_id == place.map_template_id) {
            cached = it->second;
            have_cached = true;
        }
    }
    if (!have_cached && BrpcGameDbRepository::Instance().started()) {
        BrpcGameDbRepository::LastSafePos pos;
        std::string lerr;
        if (BrpcGameDbRepository::Instance().LoadLastSafePosition(req.player_id(), &pos, &lerr) &&
            pos.exists && pos.map_template_id == place.map_template_id) {
            cached.realm_id = pos.realm_id;
            cached.map_template_id = pos.map_template_id;
            cached.x = pos.x;
            cached.y = pos.y;
            cached.z = pos.z;
            cached.yaw = pos.yaw;
            cached.position_version = pos.position_version;
            have_cached = true;
        }
    }
    if (have_cached && static_data->InBounds(cached.x, cached.y, cached.z) &&
        static_data->IsWalkable(cached.x, cached.z)) {
        sx = cached.x;
        sy = cached.y;
        sz = cached.z;
        syaw = cached.yaw;
        // 上次安全点若贴在 Y 盒底，那是坠落被记下来的，进图时抬回出生高度。
        if (sy <= static_data->bounds_min().y + 2.f)
            sy = static_data->default_spawn().position.y;
        recovery = "REENTER_FROM_SAFE_POS";
    } else if (have_cached) {
        recovery = "SPAWN_FALLBACK";
    }
    MapScenePolicy pol;
    const bool have_pol = MapCatalog::Instance().GetScenePolicy(place.map_template_id, &pol);
    // 地图清单里 bot_spawn_radius > 0 时，名字以 Bot 开头的人落在该圆内，不用上次安全点。
    // 真人有可走安全点时仍回到那个点。
    const std::string &pname = attrs.player_name();
    const bool load_bot = pname.size() >= 3 && pname.compare(0, 3, "Bot") == 0;
    if (load_bot && have_pol && pol.bot_spawn_radius > 0.f) {
        const float y = static_data->default_spawn().position.y;
        float nx = pol.bot_spawn_x, ny = y, nz = pol.bot_spawn_z;
        if (static_data->FindDiskSpawn(req.player_id(), pol.bot_spawn_x, y, pol.bot_spawn_z,
                                       pol.bot_spawn_radius, &nx, &ny, &nz)) {
            sx = nx;
            sy = ny;
            sz = nz;
        }
        recovery = "SPAWN_BOT_DISK";
    } else if (place.map_template_id == 1002 && recovery != "REENTER_FROM_SAFE_POS") {
        // 没有可走安全点时，Y 用模板出生高度，XZ 落在模板出生点周围 250 格内。
        // 250 格 × 8 米，大约 2 公里。
        ApplyTemplateSpawn(place.map_template_id, &sx, &sy, &sz);
        recovery = "SPAWN_FALLBACK";
    }
    if (recovery == "SPAWN_FALLBACK" && load_bot && place.map_template_id == 1002) {
        float nx = sx, ny = sy, nz = sz;
        if (static_data->FindNearbySpawn(req.player_id(), sx, sy, sz, 250, &nx, &ny, &nz)) {
            sx = nx;
            sy = ny;
            sz = nz;
        }
    } else if (recovery == "SPAWN_FALLBACK" && have_pol && pol.spawn_scatter_radius > 0.f) {
        float nx = sx, ny = sy, nz = sz;
        if (static_data->FindScatteredSpawn(sx, sy, sz, pol.spawn_scatter_radius, req.player_id(),
                                            &nx, &ny, &nz)) {
            sx = nx;
            sy = ny;
            sz = nz;
        }
    }
    if (PinObserverSpawn(req.player_id(), place.map_template_id, &sx, &sy, &sz))
        recovery = "SPAWN_FIXED_819";
    const int view_r =
        (have_pol && pol.aoi_view_radius_cells >= 0) ? pol.aoi_view_radius_cells : -1;
    const int max_vis = have_pol ? pol.aoi_max_visible : -1;
    MapEntity me;
    me.player_id = req.player_id();
    me.player_name = attrs.player_name();
    me.x = sx;
    me.y = sy;
    me.z = sz;
    me.yaw = syaw;
    me.hp = attrs.hp();
    me.max_hp = attrs.max_hp();
    me.hero_id = attrs.hero_id();
    me.profession_id = attrs.profession_id() != 0 ? attrs.profession_id()
                                                  : (attrs.hero_id() == 2 ? 2u : 1u);
    me.move_speed = attrs.move_speed() > 0.f ? attrs.move_speed() : 10.f;
    GameLogicGetBoundMeta(req.player_id(), &me.gateway_instance_id, &me.session_id, nullptr,
                          nullptr);
    if (have_meta && !meta_snap.session_id.empty())
        me.session_id = meta_snap.session_id;
    MapEntity self;
    std::vector<MapEntity> snap;
    AoiPushBatch pushes;
    std::string rerr;
    if (!MapRuntime::Instance().Enter(place.map_instance_id, static_data, me, &self, &snap, &pushes,
                                      &rerr, view_r, max_vis)) {
        rollback_enter();
        body->set_ok(false);
        body->set_message(rerr.empty() ? "map runtime enter failed" : rerr);
        rsp->set_ok(false);
        rsp->set_message(body->message());
        return false;
    }
    body->mutable_spawn_position()->set_x(self.x);
    body->mutable_spawn_position()->set_y(self.y);
    body->mutable_spawn_position()->set_z(self.z);
    body->set_spawn_yaw(self.yaw);
    FillEntitySnapshot(self, body->mutable_self());
    for (const auto &e : snap)
        FillEntitySnapshot(e, body->add_aoi_snapshot());
    gamelogic_internal::AppendLiveMonstersToSnapshot(place.map_instance_id, place.map_template_id, static_data,
                                 body->mutable_aoi_snapshot());
    EmitAoi(pushes);
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto &slot = last_safe_[req.player_id()];
        slot.realm_id = place.realm_id != 0 ? static_cast<uint32_t>(place.realm_id) : 1;
        slot.map_template_id = place.map_template_id;
        slot.map_instance_id = place.map_instance_id;
        slot.x = self.x;
        slot.y = self.y;
        slot.z = self.z;
        slot.yaw = self.yaw;
        slot.dirty = true;
        // 清掉节流时间，让下面这次异步落库一定会发出。不能在地图线程里同步写库。
        ++slot.throttle.revision;
        slot.throttle.last_flush_ms = 0;
    }
    MaybePersistLastSafe(req.player_id(), self, place.map_instance_id, false);
    static std::atomic<uint32_t> enter_recovery_logs{0};
    if ((enter_recovery_logs.fetch_add(1, std::memory_order_relaxed) & 31) == 0) {
        LOG_INFO << "[enter_map] recovery=" << recovery << " player=" << req.player_id();
    }

    return true;
}

bool GameLogic::HandleWorldSnapshot(const game::WorldSnapshotReq &req, game::GameResponse *rsp) {
    auto *fs = rsp->mutable_full_snapshot();
    uint64_t baseline = 0;
    if (const ForwardRouteMeta *m = ForwardMetaContext::Get()) {
        if (PushReplayStore::Instance().Available() && !m->session_id.empty())
            baseline = PushReplayStore::Instance().CurrentSeq(req.player_id(), m->session_id);
    }
    if (req.last_applied_server_seq() > 0 && baseline == 0)
        baseline = req.last_applied_server_seq();
    if (!BuildFullStateSnapshot(req.player_id(), baseline, fs) || !fs->ok()) {
        const std::string code = fs->error_code().empty() ? "ERR_INTERNAL" : fs->error_code();
        const std::string msg = fs->message().empty() ? "snapshot failed" : fs->message();
        rsp->clear_full_snapshot();
        rsp->set_ok(false);
        rsp->set_error_code(code);
        rsp->set_message(msg);
        return false;
    }
    if (fs->baseline_server_seq() > 0) {
        if (const ForwardRouteMeta *m = ForwardMetaContext::Get()) {
            if (PushReplayStore::Instance().Available() && !m->session_id.empty() &&
                !PushReplayStore::Instance().CommitSnapshot(req.player_id(), m->session_id,
                                                            fs->baseline_server_seq())) {
                LOG_WARN << "WorldSnapshot commit baseline failed player_id=" << req.player_id()
                         << " baseline=" << fs->baseline_server_seq();
            }
        }
    }
    rsp->set_ok(true);
    rsp->set_error_code("OK");
    rsp->set_message("ok");
    return true;
}

bool GameLogic::HandleRespawn(const game::RespawnReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_respawn();
    body->set_ok(false);
    if (req.player_id() == 0) {
        body->set_error_code("ERR_INVALID_ARGUMENT");
        rsp->set_ok(false);
        rsp->set_message(body->error_code());
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!req.operation_id().empty() &&
            last_safe_[req.player_id()].respawn_op == req.operation_id()) {
            body->set_ok(true);
            body->set_error_code("OK");
            body->set_message("idempotent");
            body->set_life_state(LifeStateOf(req.player_id()));
            rsp->set_ok(true);
            rsp->set_message("ok");
            return true;
        }
        auto &p = profiles_[req.player_id()];
        p.set_player_id(req.player_id());
        p.set_life_state("RESPAWNING");
    }
    const uint64_t mid = req.map_instance_id() != 0 ? req.map_instance_id()
                                                    : MapRuntime::Instance().PlayerMap(req.player_id());
    const uint64_t tpl = MapInstanceRegistry::Instance().TemplateId(mid);
    auto static_data = MapCatalog::Instance().Get(tpl);
    float x = 0, y = 0, z = 0, yaw = 0;
    if (static_data) {
        const auto &sp = static_data->default_spawn();
        x = sp.position.x;
        y = sp.position.y;
        z = sp.position.z;
        yaw = sp.yaw;
        ApplyTemplateSpawn(tpl, &x, &y, &z);
        PinObserverSpawn(req.player_id(), tpl, &x, &y, &z);
    }
    MapEntity confirmed;
    AoiPushBatch pushes;
    std::string code;
    if (mid != 0 && MapRuntime::Instance().HasPlayer(mid, req.player_id())) {
        const MapMoveReject st =
            MapRuntime::Instance().Move(mid, req.player_id(), x, y, z, yaw, rsp->seq(), NowMs(),
                                        &confirmed, &pushes, &code, true);
        if (st != MapMoveReject::Ok) {
            std::lock_guard<std::mutex> lk(mu_);
            profiles_[req.player_id()].set_life_state("DEAD");
            body->set_error_code(code.empty() ? "ERR_MOVE_REJECTED" : code);
            rsp->set_ok(false);
            rsp->set_message(body->error_code());
            return false;
        }
        EmitAoi(pushes);
        FillEntitySnapshot(confirmed, body->mutable_self());
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto &p = profiles_[req.player_id()];
        p.set_hp(p.max_hp() > 0 ? p.max_hp() : 100);
        p.set_mp(p.max_mp() > 0 ? p.max_mp() : 100);
        p.set_life_state("ALIVE");
        dead_since_ms_.erase(req.player_id());
        if (!req.operation_id().empty())
            last_safe_[req.player_id()].respawn_op = req.operation_id();
        body->set_life_state("ALIVE");
    }
    combat::CombatWorld::Instance().OnPlayerRespawn(mid, req.player_id());
    body->set_ok(true);
    body->set_error_code("OK");
    body->set_message("ok");
    rsp->set_ok(true);
    rsp->set_error_code("OK");
    rsp->set_message("ok");
    return true;
}
