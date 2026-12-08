/**
 * @file GameLogicMap.cpp
 * @brief 进图、移动、离开、传送、快照与复活。
 * 从 GameLogic.cpp 原样搬迁，不改函数体。
 */
/**
 * @file GameLogic.cpp
 * @brief 玩法业务分发与内存态实现（Handle/Bind/AOI/资产同步）
 */

#include "GameLogic.h"

#include "AoiEvidence.h"
#include "AoiHoldGate.h"
#include "AoiPublishQueue.h"
#include "CombatWorld.h"
#include "CommandSpec.h"
#include "ConfigTableCenter.h"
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

namespace {

void AppendLiveMonstersToSnapshot(uint64_t map_instance_id, uint64_t map_template_id,
                                  const std::shared_ptr<const MapStaticData> &static_data,
                                  google::protobuf::RepeatedPtrField<game::EntitySnapshot> *out) {
    if (!out || map_instance_id == 0)
        return;
    const auto cfg = ConfigTableCenter::Instance().Current();
    if (map_template_id != 0 && cfg)
        combat::CombatWorld::Instance().EnsureMapSpawned(map_instance_id, map_template_id,
                                                         static_data, cfg);
    std::vector<combat::MonsterSnapshot> monsters;
    combat::CombatWorld::Instance().ListLiveMonsters(map_instance_id, &monsters);
    for (const auto &m : monsters) {
        auto *snap = out->Add();
        snap->set_player_id(m.monster_id);
        snap->set_player_name(m.name);
        snap->mutable_position()->set_x(m.x);
        snap->mutable_position()->set_y(m.y);
        snap->mutable_position()->set_z(m.z);
        snap->set_yaw(m.yaw);
        snap->set_hp(m.hp);
        snap->set_max_hp(m.max_hp);
        snap->set_state_seq(m.state_seq);
        snap->set_vx(m.vx);
        snap->set_vz(m.vz);
        snap->set_move_start_ms(m.move_start_ms);
        snap->set_entity_type(static_cast<uint32_t>(combat::EntityKind::Monster));
        snap->set_template_id(m.template_id);
        snap->set_life_state(m.life_state.empty() ? "ALIVE" : m.life_state);
    }
}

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

bool GameLogic::BuildFullStateSnapshot(uint64_t player_id, game::FullStateSnapshotRsp *out) {
    return BuildFullStateSnapshot(player_id, 0, out);
}

std::string GameLogic::LifeStateOf(uint64_t player_id) {
    auto it = profiles_.find(player_id);
    if (it == profiles_.end() || it->second.life_state().empty())
        return "ALIVE";
    return it->second.life_state();
}

bool GameLogic::BuildFullStateSnapshot(uint64_t player_id, uint64_t baseline_server_seq,
                                       game::FullStateSnapshotRsp *out) {
    if (!out || player_id == 0)
        return false;
    if (IsAssetDirty(player_id) && !TryReloadAssets(player_id)) {
        out->Clear();
        out->set_ok(false);
        out->set_player_id(player_id);
        out->set_error_code("STATE_SYNC_REQUIRED");
        out->set_message("STATE_SYNC_REQUIRED");
        return false;
    }
    out->Clear();
    std::string load_err;
    (void)EnsurePlayerLoaded(player_id, &load_err);
    game::PlayerAttributes attrs;
    const bool have_profile = GetPlayerAttributes(player_id, &attrs);
    std::unique_lock<std::mutex> lk(mu_);
    EnsurePlayer(player_id);
    out->set_player_id(player_id);
    out->set_asset_version(asset_version_[player_id]);
    for (const auto &kv : inventory_[player_id]) {
        if (kv.second == 0)
            continue;
        out->add_item_ids(kv.first);
        out->add_item_counts(kv.second);
    }
    if (have_profile)
        *out->mutable_profile() = attrs;
    else if (profiles_.count(player_id))
        *out->mutable_profile() = profiles_[player_id];
    out->set_life_state(LifeStateOf(player_id));
    out->set_snapshot_version(1);
    out->set_baseline_server_seq(baseline_server_seq);
    out->set_gamelogic_instance_id(MapInstanceRegistry::Instance().local_instance_id());

    // last_applied_server_seq 只记在 baseline 上，不能拿来裁 aoi_entities。
    // 客户端已经应用到这个 seq 时，增量是空的，全量视野不能跟着变成空列表。
    MapRuntime::FullView view;
    MapRuntime::Instance().CollectFullView(player_id, &view);
    if (!view.ready && std::string(view.step) == "viewer_not_online") {
        lk.unlock();
        std::string gw, sid;
        GameLogicGetBoundMeta(player_id, &gw, &sid, nullptr, nullptr);
        AoiPushBatch pushes;
        MapEntity self;
        std::vector<MapEntity> snap;
        if (MapRuntime::Instance().Reconnect(player_id, gw, sid, &self, &snap, &pushes))
            EmitAoi(pushes);
        MapRuntime::Instance().CollectFullView(player_id, &view);
        lk.lock();
    }
    PlacementRecord live_place;
    bool have_live_place = false;
    if (!view.ready && std::string(view.step) == "not_on_map") {
        lk.unlock();
        if (PlacementStore::Instance().Available()) {
            uint64_t presence_mid = 0;
            if (PlacementStore::Instance().GetPlayerPresence(player_id, &presence_mid) &&
                presence_mid != 0 && PlacementStore::Instance().Get(presence_mid, &live_place) &&
                live_place.state == PlacementState::Ready && live_place.map_instance_id != 0)
                have_live_place = true;
        }
        lk.lock();
    }
    // 与 MapRuntime 可见上限 200 对齐。128 会在密集视野里直接 ERR_SNAPSHOT_TOO_LARGE，恢复不了周围的人。
    uint32_t aoi_max = SnapshotAoiMaxFromEnv(200);
    if (view.ready) {
        if (view.interest.size() > aoi_max) {
            out->set_ok(false);
            out->set_error_code("ERR_SNAPSHOT_TOO_LARGE");
            out->set_message("ERR_SNAPSHOT_TOO_LARGE");
            out->set_map_instance_id(view.map_instance_id);
            LOG_INFO << "full snapshot player=" << player_id << " map=" << view.map_instance_id
                     << " radius_m=" << view.radius_m << " radius_cells=" << view.radius_cells
                     << " interest=" << view.interest.size() << " aoi=0"
                     << " ver=" << out->snapshot_version() << " baseline=" << baseline_server_seq
                     << " step=too_large cache=" << view.cache_n;
            return false;
        }
        FillEntitySnapshot(view.self, out->mutable_self());
        for (const auto &e : view.interest) {
            if (e.player_id == player_id)
                continue;
            FillEntitySnapshot(e, out->add_aoi_entities());
        }
        const uint64_t fs_tpl = MapInstanceRegistry::Instance().TemplateId(view.map_instance_id);
        AppendLiveMonstersToSnapshot(view.map_instance_id, fs_tpl,
                                     fs_tpl != 0 ? MapCatalog::Instance().Get(fs_tpl) : nullptr,
                                     out->mutable_aoi_entities());
        out->set_map_instance_id(view.map_instance_id);
        LOG_INFO << "full snapshot player=" << player_id << " map=" << view.map_instance_id
                 << " radius_m=" << view.radius_m << " radius_cells=" << view.radius_cells
                 << " interest=" << view.interest.size() << " aoi=" << out->aoi_entities_size()
                 << " ver=" << out->snapshot_version() << " baseline=" << baseline_server_seq
                 << " step=" << view.step << " cache=" << view.cache_n;
        out->set_map_template_id(MapInstanceRegistry::Instance().TemplateId(view.map_instance_id));
        out->set_owner_epoch(MapInstanceRegistry::Instance().Epoch(view.map_instance_id));
        auto sit = last_safe_.find(player_id);
        if (sit != last_safe_.end()) {
            out->set_realm_id(sit->second.realm_id);
            if (out->map_template_id() == 0)
                out->set_map_template_id(sit->second.map_template_id);
            out->set_route_version(0);
        }
        if (const ForwardRouteMeta *m = ForwardMetaContext::Get()) {
            if (m->route_version != 0)
                out->set_route_version(m->route_version);
            if (m->owner_epoch != 0)
                out->set_owner_epoch(m->owner_epoch);
        }
        out->set_recovery_reason("INSTANCE_LIVE");
    } else if (std::string(view.step) != "not_on_map") {
        out->set_ok(false);
        out->set_error_code(gameproto::kErrAoiResyncRequired);
        out->set_message("AOI interest not ready");
        out->set_player_id(player_id);
        if (view.map_instance_id != 0)
            out->set_map_instance_id(view.map_instance_id);
        LOG_INFO << "full snapshot player=" << player_id << " map=" << view.map_instance_id
                 << " radius_m=" << view.radius_m << " radius_cells=" << view.radius_cells
                 << " interest=0 aoi=0 ver=" << out->snapshot_version()
                 << " baseline=" << baseline_server_seq << " step=" << view.step
                 << " cache=" << view.cache_n;
        return false;
    } else {
        out->set_recovery_reason("NOT_ON_MAP");
        auto sit = last_safe_.find(player_id);
        if (sit != last_safe_.end() && sit->second.map_template_id != 0) {
            out->set_realm_id(sit->second.realm_id);
            out->set_map_template_id(sit->second.map_template_id);
            out->mutable_self()->set_player_id(player_id);
            out->mutable_self()->mutable_position()->set_x(sit->second.x);
            out->mutable_self()->mutable_position()->set_y(sit->second.y);
            out->mutable_self()->mutable_position()->set_z(sit->second.z);
            out->mutable_self()->set_yaw(sit->second.yaw);
            out->set_recovery_reason("REENTER_FROM_SAFE_POS");
            if (sit->second.map_instance_id != 0)
                out->set_map_instance_id(sit->second.map_instance_id);
        }
        // 人已经在线上时，本逻辑的 MapRuntime 可能还没有他（登录绑到了另一台 GameLogic）。
        // 快照不带真实 map_instance_id 的话，客户端只能再发一次 EnterMap。
        if (have_live_place) {
            out->set_map_instance_id(live_place.map_instance_id);
            if (live_place.map_template_id != 0)
                out->set_map_template_id(live_place.map_template_id);
            if (live_place.realm_id != 0)
                out->set_realm_id(live_place.realm_id);
            if (live_place.owner_epoch != 0)
                out->set_owner_epoch(live_place.owner_epoch);
            if (live_place.route_version != 0)
                out->set_route_version(live_place.route_version);
            if (!live_place.owner_logic_server_id.empty())
                out->set_gamelogic_instance_id(live_place.owner_logic_server_id);
        }
        // 这个逻辑上没有该玩家的权威视野。ok=true 加空 aoi_entities 会被客户端当成全量替换，把周围的人删掉。
        out->set_ok(false);
        out->clear_aoi_entities();
        out->set_error_code(gameproto::kErrAoiResyncRequired);
        out->set_message("snapshot not on this owner");
        LOG_INFO << "full snapshot not on owner player=" << player_id
                 << " map=" << out->map_instance_id() << " logic=" << out->gamelogic_instance_id()
                 << " baseline=" << baseline_server_seq;
        return false;
    }
    out->set_ok(true);
    out->set_error_code("OK");
    out->set_message("ok");
    return true;
}

void GameLogic::SetLifeStateForTest(uint64_t player_id, int32_t hp, const std::string &life_state) {
    std::string err;
    (void)EnsurePlayerLoaded(player_id, &err);
    std::lock_guard<std::mutex> lk(mu_);
    EnsurePlayer(player_id);
    auto &p = profiles_[player_id];
    p.set_player_id(player_id);
    p.set_hp(hp);
    if (p.max_hp() <= 0)
        p.set_max_hp(100);
    p.set_life_state(life_state);
}

void GameLogic::MaybePersistLastSafe(uint64_t player_id, const MapEntity &e,
                                     uint64_t map_instance_id, bool force) {
    const uint64_t tpl = MapInstanceRegistry::Instance().TemplateId(map_instance_id);
    auto static_data = MapCatalog::Instance().Get(tpl);
    if (!static_data || !static_data->InBounds(e.x, e.y, e.z) || !static_data->IsWalkable(e.x, e.z))
        return;
    int64_t flush_ms = 5000;
    float flush_dist = 4.f;
    SafePosFlushMsFromEnv(&flush_ms);
    SafePosFlushDistFromEnv(&flush_dist);
    LastSafeMem mem;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto &slot = last_safe_[player_id];
        slot.map_instance_id = map_instance_id;
        if (tpl != 0)
            slot.map_template_id = tpl;
        const float dx = e.x - slot.x, dy = e.y - slot.y, dz = e.z - slot.z;
        const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        slot.x = e.x;
        slot.y = e.y;
        slot.z = e.z;
        slot.yaw = e.yaw;
        slot.dirty = true;
        const int64_t now = NowMs();
        if (!force && slot.last_flush_ms != 0 && (now - slot.last_flush_ms) < flush_ms &&
            dist < flush_dist)
            return;
        if (!force)
            slot.last_flush_ms = now;
        mem = slot;
    }
    (void)mem;
    // 权威坐标已经写进 MapRuntime。节流落库走卸载池，避免同步 GameDB 占住这条线的 MoveRsp。
    if (!force) {
        if (RpcOffloadPool::Instance().TryPost([player_id] {
                GameLogic::Instance().FlushLastSafe(player_id, "throttle");
            })) {
            OpsMetrics::Instance().IncSafePosDeferred();
            return;
        }
        OpsMetrics::Instance().IncSafePosDeferFail();
        std::lock_guard<std::mutex> lk(mu_);
        last_safe_[player_id].last_flush_ms = 0;
        return;
    }
    FlushLastSafe(player_id, force ? "force" : "throttle");
}

void GameLogic::FlushLastSafe(uint64_t player_id, const char *reason) {
    LastSafeMem mem;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = last_safe_.find(player_id);
        if (it == last_safe_.end() || !it->second.dirty || it->second.map_template_id == 0)
            return;
        mem = it->second;
    }
    if (BrpcGameDbRepository::Instance().started()) {
        BrpcGameDbRepository::LastSafePos pos;
        pos.player_id = player_id;
        pos.realm_id = mem.realm_id;
        pos.map_template_id = mem.map_template_id;
        pos.x = mem.x;
        pos.y = mem.y;
        pos.z = mem.z;
        pos.yaw = mem.yaw;
        uint64_t ver = 0;
        bool skipped = false;
        std::string err;
        if (BrpcGameDbRepository::Instance().SaveLastSafePosition(pos, 0, &ver, &skipped, &err) &&
            !skipped) {
            std::lock_guard<std::mutex> lk(mu_);
            auto &slot = last_safe_[player_id];
            slot.position_version = ver;
            slot.last_flush_ms = NowMs();
            slot.dirty = false;
            return;
        }
        if (!err.empty())
            LOG_WARN << "FlushLastSafe failed player=" << player_id << " err=" << err;
    }
    std::lock_guard<std::mutex> lk(mu_);
    last_safe_[player_id].last_flush_ms = NowMs();
}

void GameLogic::FlushAllLastSafe(const char *reason) {
    std::vector<uint64_t> ids = MapRuntime::Instance().ListPlayers();
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto &kv : last_safe_) {
            if (kv.second.dirty)
                ids.push_back(kv.first);
        }
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    for (uint64_t pid : ids) {
        MapEntity self;
        uint64_t mid = 0;
        if (MapRuntime::Instance().SnapshotView(pid, &self, nullptr, &mid))
            MaybePersistLastSafe(pid, self, mid, true);
        else
            FlushLastSafe(pid, reason);
    }
}

namespace {

// EnterMap：解析权威 placement（Formal / meta / ResolveOrCreate）。失败时已写 rsp。
bool ResolveEnterMapPlacement(const game::EnterMapReq &req, MapPlacementRecord *out_place,
                              ForwardRouteMeta *out_meta, bool *out_have_meta, bool *out_formalish,
                              game::EnterMapRsp *body, game::GameResponse *rsp) {
    MapPlacementRecord place;
    ForwardRouteMeta meta_snap;
    bool have_meta = false;
    if (const ForwardRouteMeta *meta = ForwardMetaContext::Get()) {
        meta_snap = *meta;
        have_meta = true;
    }
    const bool formalish = MapInstanceRegistry::Instance().require_lease() || FormalModeEnabled();

    if (have_meta && meta_snap.map_instance_id != 0) {
        if (formalish) {
            PlacementRecord auth;
            std::string ferr;
            if (!FetchAuthorityPlacement(meta_snap.map_instance_id, &auth, &ferr)) {
                body->set_message(ferr);
                rsp->set_ok(false);
                rsp->set_message(body->message());
                return false;
            }
            std::string code;
            if (!ValidateLocalAuthorityWrite(auth, meta_snap.owner_epoch, meta_snap.route_version,
                                             &code, formalish)) {
                body->set_message(code);
                rsp->set_ok(false);
                rsp->set_message(body->message());
                return false;
            }
            place.map_instance_id = auth.map_instance_id;
            place.owner_epoch = auth.owner_epoch;
            place.route_version = auth.route_version;
            place.owner_gamelogic_id = auth.owner_logic_server_id;
            place.map_template_id =
                auth.map_template_id != 0 ? auth.map_template_id : req.map_template_id();
            place.realm_id = auth.realm_id != 0 ? auth.realm_id : req.realm_id();
            place.lease_until_unix = auth.lease_until;
            place.kind = auth.kind;
            place.line_no = auth.line_no;
            place.soft_cap = auth.soft_cap;
            place.hard_cap = auth.hard_cap;
        } else {
            if (!meta_snap.gamelogic_instance_id.empty() &&
                meta_snap.gamelogic_instance_id !=
                    MapInstanceRegistry::Instance().local_instance_id()) {
                body->set_message("ERR_WRONG_GAMELOGIC_OWNER");
                rsp->set_ok(false);
                rsp->set_message(body->message());
                return false;
            }
            place.map_instance_id = meta_snap.map_instance_id;
            place.owner_epoch = meta_snap.owner_epoch;
            place.route_version = meta_snap.route_version;
            place.owner_gamelogic_id = meta_snap.gamelogic_instance_id;
            place.map_template_id = req.map_template_id();
            place.realm_id = req.realm_id();
            PlacementRecord prec;
            std::string ignore;
            if (FetchAuthorityPlacement(place.map_instance_id, &prec, &ignore)) {
                place.lease_until_unix = prec.lease_until;
                place.kind = prec.kind;
                place.line_no = prec.line_no;
                place.soft_cap = prec.soft_cap;
                place.hard_cap = prec.hard_cap;
            }
        }
    } else if (formalish) {
        // Formal：GameLogic 不得 ResolveOrCreate 隐式 Claim；必须已有权威实例
        if (req.map_instance_id() == 0) {
            body->set_message("ERR_PLACEMENT_REQUIRED");
            rsp->set_ok(false);
            rsp->set_message(body->message());
            return false;
        }
        PlacementRecord auth;
        std::string ferr;
        if (!FetchAuthorityPlacement(req.map_instance_id(), &auth, &ferr)) {
            body->set_message(ferr);
            rsp->set_ok(false);
            rsp->set_message(body->message());
            return false;
        }
        std::string code;
        if (!ValidateLocalAuthorityWrite(auth, 0, 0, &code, formalish)) {
            body->set_message(code);
            rsp->set_ok(false);
            rsp->set_message(body->message());
            return false;
        }
        place.map_instance_id = auth.map_instance_id;
        place.owner_epoch = auth.owner_epoch;
        place.route_version = auth.route_version;
        place.owner_gamelogic_id = auth.owner_logic_server_id;
        place.map_template_id =
            auth.map_template_id != 0 ? auth.map_template_id : req.map_template_id();
        place.realm_id = auth.realm_id != 0 ? auth.realm_id : req.realm_id();
        place.lease_until_unix = auth.lease_until;
        place.kind = auth.kind;
        place.line_no = auth.line_no;
        place.soft_cap = auth.soft_cap;
        place.hard_cap = auth.hard_cap;
    } else {
        if (PlacementStore::Instance().Available()) {
            ResolveOrCreateInput in;
            in.realm_id = req.realm_id();
            in.map_template_id = req.map_template_id();
            in.map_instance_id = req.map_instance_id();
            ResolveOrCreateResult pout;
            if (!PlacementStore::Instance().ResolveOrCreate(in, &pout) || !pout.ok) {
                body->set_message(pout.message.empty() ? "placement failed" : pout.message);
                rsp->set_ok(false);
                rsp->set_message(body->message());
                return false;
            }
            place.map_instance_id = pout.placement.map_instance_id;
            place.owner_epoch = pout.placement.owner_epoch;
            place.route_version = pout.placement.route_version;
            place.owner_gamelogic_id = pout.placement.owner_logic_server_id;
            place.map_template_id = pout.placement.map_template_id;
            place.realm_id = pout.placement.realm_id;
            place.lease_until_unix = pout.placement.lease_until;
            place.kind = pout.placement.kind;
            place.line_no = pout.placement.line_no;
            place.soft_cap = pout.placement.soft_cap;
            place.hard_cap = pout.placement.hard_cap;
        } else {
            if (MapPlacement::Instance().owners().empty())
                MapPlacement::Instance().ConfigureOwners(
                    {MapInstanceRegistry::Instance().local_instance_id()});
            if (!MapPlacement::Instance().ResolveOrAllocate(req.realm_id(), req.map_template_id(),
                                                            req.map_instance_id(), &place)) {
                body->set_message("placement failed");
                rsp->set_ok(false);
                rsp->set_message(body->message());
                return false;
            }
        }
        if (place.owner_gamelogic_id != MapInstanceRegistry::Instance().local_instance_id()) {
            body->set_message("ERR_WRONG_GAMELOGIC_OWNER");
            rsp->set_ok(false);
            rsp->set_message(body->message());
            return false;
        }
    }

    if (formalish && place.lease_until_unix <= 0) {
        body->set_message("ERR_LEASE_MISSING");
        rsp->set_ok(false);
        rsp->set_message(body->message());
        return false;
    }

    *out_place = place;
    *out_meta = meta_snap;
    *out_have_meta = have_meta;
    *out_formalish = formalish;
    return true;
}

// 无 Gateway meta 时自行 UpdatePlayerRoute；失败已写 rsp。
bool EnterMapUpdateRoute(const game::EnterMapReq &req, const MapPlacementRecord &place,
                         const ForwardRouteMeta &meta_snap, bool have_meta, uint64_t *route_ver,
                         const std::function<void()> &rollback_enter, game::EnterMapRsp *body,
                         game::GameResponse *rsp) {
    // Session 路由：Gateway 编排路径（meta 已带 map）由 Gateway Update/Transfer 写权威；
    // Logic 仅在无 meta 直连路径上自行 Update，避免 brpc yield 后二次 fence 校验踩踏。
    *route_ver = place.route_version;
    const bool gateway_routed = have_meta && meta_snap.map_instance_id != 0;
    const std::string fence = have_meta ? meta_snap.fence_token : std::string();
    if (!gateway_routed && !fence.empty()) {
        uint64_t rv = 0;
        std::string err;
        bool route_ok = false;
        const uint64_t pid =
            (have_meta && meta_snap.player_id != 0) ? meta_snap.player_id : req.player_id();
        if (SessionRpcClient::Instance().ready()) {
            sess::UpdatePlayerRouteRequest ureq;
            ureq.set_player_id(pid);
            ureq.set_fence_token(fence);
            ureq.set_gamelogic_instance_id(MapInstanceRegistry::Instance().local_instance_id());
            ureq.set_map_instance_id(place.map_instance_id);
            ureq.set_map_owner_epoch(place.owner_epoch);
            ureq.set_route_version(0);
            sess::UpdatePlayerRouteResponse ursp;
            route_ok = SessionRpcClient::Instance().UpdatePlayerRoute(ureq, &ursp) && ursp.ok();
            if (route_ok)
                rv = ursp.route_version();
            else
                err = ursp.message();
        } else if (SessionStore::Instance().Available()) {
            route_ok = SessionStore::Instance().UpdatePlayerRoute(
                pid, fence, MapInstanceRegistry::Instance().local_instance_id(),
                place.map_instance_id, place.owner_epoch, 0, "", "", &rv, &err);
        } else {
            route_ok = true;
        }
        if (!route_ok) {
            rollback_enter();
            body->set_message(err.empty() ? "update route failed" : err);
            rsp->set_ok(false);
            rsp->set_message(body->message());
            return false;
        }
        if (rv != 0)
            *route_ver = rv;
    } else if (gateway_routed && meta_snap.route_version != 0) {
        *route_ver = meta_snap.route_version;
    }

    return true;
}

}  // namespace

bool GameLogic::HandleEnterMap(const game::EnterMapReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_enter_map();
    body->set_ok(false);
    if (req.player_id() == 0 || req.map_template_id() == 0) {
        body->set_message("invalid player or template");
        rsp->set_ok(false);
        rsp->set_message(body->message());
        return false;
    }

    MapPlacementRecord place;
    ForwardRouteMeta meta_snap;
    bool have_meta = false;
    bool formalish = false;
    if (!ResolveEnterMapPlacement(req, &place, &meta_snap, &have_meta, &formalish, body, rsp))
        return false;

    if (!MapInstanceRegistry::Instance().Claim(place.map_instance_id, place.map_template_id,
                                               place.owner_epoch, place.lease_until_unix)) {
        body->set_message("claim rejected");
        rsp->set_ok(false);
        rsp->set_message(body->message());
        return false;
    }
    {
        const uint64_t old_mid = MapRuntime::Instance().PlayerMap(req.player_id());
        if (old_mid != 0 && old_mid != place.map_instance_id)
            MapInstanceRegistry::Instance().RemovePlayer(old_mid, req.player_id());
    }
    MapInstanceRegistry::Instance().AddPlayer(place.map_instance_id, req.player_id());

    // Redis occ 是分线权威。GameLogic 进程内 entity 在宽限过期后可能仍在，
    // 进图快照会把已下线 bot 同步给客户端（监控 1 人、画面几十个模型）。
    if (PlacementStore::Instance().Available()) {
        std::vector<uint64_t> occ;
        if (PlacementStore::Instance().ListOccupants(place.map_instance_id, &occ)) {
            std::unordered_set<uint64_t> keep(occ.begin(), occ.end());
            keep.insert(req.player_id());
            AoiPushBatch drops;
            const size_t n = MapRuntime::Instance().DropExcept(place.map_instance_id, keep, &drops);
            if (n > 0) {
                EmitAoi(drops);
                LOG_INFO << "EnterMap drop ghost entities map=" << place.map_instance_id
                         << " n=" << n << " occ=" << occ.size();
            }
        }
    }

    auto rollback_enter = [&]() {
        MapInstanceRegistry::Instance().RemovePlayer(place.map_instance_id, req.player_id());
        PlacementStore::Instance().ReleaseByPlayer(req.player_id());
    };

    std::shared_ptr<const MapStaticData> static_data =
        MapCatalog::Instance().Get(place.map_template_id);
    if (!static_data) {
        rollback_enter();
        body->set_message("ERR_MAP_UNKNOWN_TEMPLATE");
        body->set_map_template_id(place.map_template_id);
        rsp->set_ok(false);
        rsp->set_message(body->message());
        return false;
    }
    {
        const std::string client_hash = MapStaticData::NormalizeSha256Hex(req.map_data_sha256());
        const bool ver_bad =
            req.map_data_version() != 0 && req.map_data_version() != static_data->data_version();
        const bool hash_bad = !client_hash.empty() && client_hash != static_data->sha256();
        if (ver_bad || hash_bad) {
            rollback_enter();
            body->set_message("ERR_MAP_DATA_MISMATCH");
            body->set_map_template_id(static_data->map_template_id());
            body->set_map_data_version(static_data->data_version());
            body->set_map_data_sha256(static_data->sha256());
            rsp->set_ok(false);
            rsp->set_message(body->message());
            return false;
        }
    }

    uint64_t route_ver = 0;
    if (!EnterMapUpdateRoute(req, place, meta_snap, have_meta, &route_ver, rollback_enter, body,
                             rsp))
        return false;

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
        MapLineView::FillLines(req.realm_id(), place.map_template_id, body->mutable_lines());

    if (static_data) {
        bool spawn_done = false;
        if (!EnterMapApplySpawn(req, place, meta_snap, have_meta, route_ver, static_data,
                                rollback_enter, body, rsp, &spawn_done))
            return false;
        if (spawn_done)
            return true;
    }

    PlacementStore::Instance().ConfirmSlot(req.player_id(), place.map_instance_id);
    rsp->set_ok(true);
    rsp->set_message("entered");
    static std::atomic<uint32_t> enter_ok_logs{0};
    if ((enter_ok_logs.fetch_add(1, std::memory_order_relaxed) & 31) == 0) {
        LOG_INFO << "[enter_map] player=" << req.player_id() << " map=" << place.map_instance_id
                 << " epoch=" << place.owner_epoch
                 << " gl=" << MapInstanceRegistry::Instance().local_instance_id();
    }
    // 进图结果只走这次 Dispatch 的 EnterMapRsp（客户端按请求 seq 匹配）。
    // 先 Push enter_map_notify 会在同一条 Gateway 连接上排到回包前面；那一帧若只写进
    // 用户态 send_buf，后面的 seq 回包和心跳都出不去，关闭时未读请求还会让 close() 发 RST。
    return true;
}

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
            AppendLiveMonstersToSnapshot(place.map_instance_id, place.map_template_id, static_data,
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
    AppendLiveMonstersToSnapshot(place.map_instance_id, place.map_template_id, static_data,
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
        slot.last_flush_ms = 0;
    }
    MaybePersistLastSafe(req.player_id(), self, place.map_instance_id, false);
    static std::atomic<uint32_t> enter_recovery_logs{0};
    if ((enter_recovery_logs.fetch_add(1, std::memory_order_relaxed) & 31) == 0) {
        LOG_INFO << "[enter_map] recovery=" << recovery << " player=" << req.player_id();
    }

    return true;
}

bool GameLogic::HandleInteractPortal(const game::InteractPortalReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_interact_portal();
    body->set_ok(false);
    body->set_portal_id(req.portal_id());
    MapEntity self;
    uint64_t mid = 0;
    if (!MapRuntime::Instance().SnapshotView(req.player_id(), &self, nullptr, &mid) || mid == 0) {
        body->set_message("not on map");
        body->set_error_code(gameproto::kErrNotOnMap);
        rsp->set_ok(false);
        rsp->set_error_code(gameproto::kErrNotOnMap);
        rsp->set_message(body->message());
        return false;
    }
    const uint64_t from = MapInstanceRegistry::Instance().TemplateId(mid);
    MapPortal portal;
    if (from == 0 || !MapCatalog::Instance().GetPortal(from, req.portal_id(), &portal)) {
        body->set_message("unknown portal");
        body->set_error_code(gameproto::kErrPortalUnknown);
        rsp->set_ok(false);
        rsp->set_error_code(gameproto::kErrPortalUnknown);
        rsp->set_message(body->message());
        return false;
    }
    if (!PlayerNearPortal(portal, self.x, self.z)) {
        body->set_message("too far from portal");
        body->set_error_code(gameproto::kErrPortalTooFar);
        rsp->set_ok(false);
        rsp->set_error_code(gameproto::kErrPortalTooFar);
        rsp->set_message(body->message());
        return false;
    }
    body->set_ok(true);
    body->set_message("ok");
    body->set_portal_id(portal.portal_id);
    body->set_from_map_template_id(from);
    body->set_map_template_id(portal.to_map_template_id);
    rsp->set_ok(true);
    rsp->set_message("ok");
    return true;
}

bool GameLogic::HandleLeaveMap(const game::LeaveMapReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_leave_map();
    body->set_ok(false);
    if (req.map_instance_id() == 0 ||
        !MapInstanceRegistry::Instance().PlayerOnMap(req.map_instance_id(), req.player_id())) {
        body->set_message("not on map");
        rsp->set_ok(false);
        rsp->set_message(body->message());
        return false;
    }
    AoiPushBatch pushes;
    MapEntity self;
    uint64_t mid = req.map_instance_id();
    MapRuntime::Instance().SnapshotView(req.player_id(), &self, nullptr, &mid);
    MapRuntime::Instance().Leave(req.map_instance_id(), req.player_id(), &pushes);
    combat::CombatWorld::Instance().OnPlayerLeaveMap(req.map_instance_id(), req.player_id());
    MapInstanceRegistry::Instance().RemovePlayer(req.map_instance_id(), req.player_id());
    PlacementStore::Instance().ReleaseByPlayer(req.player_id());
    EmitAoi(pushes);
    if (self.player_id != 0)
        MaybePersistLastSafe(req.player_id(), self, mid != 0 ? mid : req.map_instance_id(), true);
    else
        FlushLastSafe(req.player_id(), "leave_map");
    body->set_ok(true);
    body->set_message("left");
    rsp->set_ok(true);
    rsp->set_message("left");
    return true;
}

bool GameLogic::HandleMapPing(const game::MapPingReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_map_ping();
    body->set_ok(false);
    ForwardRouteMeta meta_snap;
    bool have_meta = false;
    if (const ForwardRouteMeta *meta = ForwardMetaContext::Get()) {
        meta_snap = *meta;
        have_meta = true;
    }
    const bool formalish = MapInstanceRegistry::Instance().require_lease() || FormalModeEnabled();
    if (have_meta && meta_snap.map_instance_id != 0) {
        if (!MapInstanceRegistry::Instance().AcceptWrite(meta_snap.map_instance_id,
                                                         meta_snap.owner_epoch)) {
            body->set_message("ERR_STALE_EPOCH");
            rsp->set_ok(false);
            rsp->set_message(body->message());
            return false;
        }
        if (formalish) {
            PlacementRecord auth;
            std::string ferr;
            if (!FetchAuthorityPlacement(meta_snap.map_instance_id, &auth, &ferr)) {
                body->set_message(ferr);
                rsp->set_ok(false);
                rsp->set_message(body->message());
                return false;
            }
            std::string code;
            if (!ValidateLocalAuthorityWrite(auth, meta_snap.owner_epoch, meta_snap.route_version,
                                             &code, formalish)) {
                body->set_message(code);
                rsp->set_ok(false);
                rsp->set_message(body->message());
                return false;
            }
        }
    }
    if (!MapInstanceRegistry::Instance().PlayerOnMap(req.map_instance_id(), req.player_id())) {
        body->set_message("not on map");
        rsp->set_ok(false);
        rsp->set_message(body->message());
        return false;
    }
    body->set_ok(true);
    body->set_message("pong");
    body->set_owner_epoch(MapInstanceRegistry::Instance().Epoch(req.map_instance_id()));
    body->set_player_count(MapInstanceRegistry::Instance().PlayerCount(req.map_instance_id()));
    body->set_gamelogic_instance_id(MapInstanceRegistry::Instance().local_instance_id());
    rsp->set_ok(true);
    rsp->set_message("pong");
    return true;
}

bool GameLogic::HandleMove(const game::MoveReq &req, game::GameResponse *rsp) {
    const auto move_t0 = std::chrono::steady_clock::now();
    struct MoveSpan {
        uint64_t player = 0;
        std::chrono::steady_clock::time_point t0;
        ~MoveSpan() {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
            NotePktStage("move", "rpc", ms, 0, player, 0, 0, 0);
        }
    } move_span;
    move_span.player = req.player_id();
    move_span.t0 = move_t0;
    auto *body = rsp->mutable_move();
    body->set_ok(false);
    if (req.player_id() == 0 || req.map_instance_id() == 0 || !req.has_position()) {
        body->set_error_code("ERR_INVALID_ARG");
        body->set_message("invalid move");
        rsp->set_ok(false);
        rsp->set_message(body->message());
        return false;
    }
    ForwardRouteMeta meta_snap;
    bool have_meta = false;
    if (const ForwardRouteMeta *meta = ForwardMetaContext::Get()) {
        meta_snap = *meta;
        have_meta = true;
    }
    if (have_meta && meta_snap.map_instance_id != 0 &&
        meta_snap.map_instance_id != req.map_instance_id()) {
        body->set_error_code("ERR_MAP_MISMATCH");
        body->set_message("map_instance_id mismatch");
        rsp->set_ok(false);
        rsp->set_message(body->message());
        return false;
    }
    if (have_meta && meta_snap.owner_epoch != 0 &&
        !MapInstanceRegistry::Instance().AcceptWrite(req.map_instance_id(),
                                                     meta_snap.owner_epoch)) {
        body->set_error_code("ERR_STALE_EPOCH");
        body->set_message("ERR_STALE_EPOCH");
        rsp->set_ok(false);
        rsp->set_message(body->message());
        return false;
    }
    if (!MapInstanceRegistry::Instance().PlayerOnMap(req.map_instance_id(), req.player_id()) &&
        !MapRuntime::Instance().HasPlayer(req.map_instance_id(), req.player_id())) {
        body->set_error_code(gameproto::kErrMapNotLoaded);
        body->set_message("map not loaded");
        rsp->set_ok(false);
        rsp->set_message(body->message());
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (LifeStateOf(req.player_id()) == "DEAD" ||
            LifeStateOf(req.player_id()) == "RESPAWNING") {
            body->set_error_code("ERR_PLAYER_DEAD");
            body->set_message("ERR_PLAYER_DEAD");
            rsp->set_ok(false);
            rsp->set_message(body->message());
            return false;
        }
        auto pit = profiles_.find(req.player_id());
        if (pit != profiles_.end() && pit->second.hp() <= 0) {
            pit->second.set_life_state("DEAD");
            body->set_error_code("ERR_PLAYER_DEAD");
            body->set_message("ERR_PLAYER_DEAD");
            rsp->set_ok(false);
            rsp->set_message(body->message());
            return false;
        }
    }
    MapEntity confirmed;
    AoiPushBatch pushes;
    std::string code;
    AoiEnterMoveTiming();
    const auto move_exec_t0 = std::chrono::steady_clock::now();
    const MapMoveReject st = MapRuntime::Instance().Move(
        req.map_instance_id(), req.player_id(), req.position().x(), req.position().y(),
        req.position().z(), req.yaw(), rsp->seq(), NowMs(), &confirmed, &pushes, &code, false,
        req.client_time_ms());
    AoiLeaveMoveTiming();
    AoiNoteMoveStage(AoiMoveStage::MoveExec,
                     std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::steady_clock::now() - move_exec_t0)
                         .count(),
                     false, false);
    {
        const char *result = "other";
        switch (st) {
        case MapMoveReject::Ok:
            result = "ok";
            break;
        case MapMoveReject::StaleSeq:
            result = "stale_seq";
            break;
        case MapMoveReject::TooFast:
            result = "too_fast";
            break;
        case MapMoveReject::OutOfBounds:
            result = "out_of_bounds";
            break;
        case MapMoveReject::NotOnMap:
            result = "not_on_map";
            break;
        case MapMoveReject::Disconnected:
            result = "disconnected";
            break;
        default:
            result = "other";
            break;
        }
        AoiNoteMoveRequest(result, req.player_id());
    }
    if (st != MapMoveReject::Ok) {
        body->set_error_code(code.empty() ? "ERR_MOVE_REJECTED" : code);
        body->set_message(body->error_code());
        // 拒绝时仍回写权威坐标，避免客户端本地飞远后再被大跳拉回。
        MapEntity cur;
        std::vector<MapEntity> ignore_aoi;
        uint64_t mid = 0;
        if (MapRuntime::Instance().SnapshotView(req.player_id(), &cur, &ignore_aoi, &mid) &&
            mid == req.map_instance_id()) {
            body->mutable_position()->set_x(cur.x);
            body->mutable_position()->set_y(cur.y);
            body->mutable_position()->set_z(cur.z);
            body->set_yaw(cur.yaw);
            body->set_state_seq(cur.state_seq);
            body->set_server_time_ms(NowMs());
        }
        rsp->set_ok(false);
        rsp->set_message(body->message());
        LOG_INFO << "move player_id=" << req.player_id() << " req=" << req.position().x() << ","
                 << req.position().y() << "," << req.position().z()
                 << " accepted=" << (body->has_position() ? body->position().x() : 0) << ","
                 << (body->has_position() ? body->position().y() : 0) << ","
                 << (body->has_position() ? body->position().z() : 0)
                 << " error_code=" << body->error_code();
        return false;
    }
    EmitAoi(pushes);
    MaybePersistLastSafe(req.player_id(), confirmed, req.map_instance_id(), false);
    body->set_ok(true);
    body->clear_error_code();
    body->clear_message();
    body->mutable_position()->set_x(confirmed.x);
    body->mutable_position()->set_y(confirmed.y);
    body->mutable_position()->set_z(confirmed.z);
    body->set_yaw(confirmed.yaw);
    body->set_state_seq(confirmed.state_seq);
    body->set_server_time_ms(NowMs());
    rsp->set_ok(true);
    rsp->set_message("ok");
    const float adx = confirmed.x - req.position().x();
    const float ady = confirmed.y - req.position().y();
    const float adz = confirmed.z - req.position().z();
    if (adx * adx + ady * ady + adz * adz > 0.05f * 0.05f) {
        LOG_INFO << "move player_id=" << req.player_id() << " req=" << req.position().x() << ","
                 << req.position().y() << "," << req.position().z() << " accepted=" << confirmed.x
                 << "," << confirmed.y << "," << confirmed.z << " error_code=OK";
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
