/**
 * @file GameLogicSnapshot.cpp
 * @brief 角色全量快照、可见实体与地图归属信息。
 */
#include "GameLogic.h"

#include "CombatWorld.h"
#include "ConfigTableCenter.h"
#include "ForwardMetaContext.h"
#include "GameLogicEnvConfig.h"
#include "GameLogicInternal.h"
#include "GameLogicServiceImpl.h"
#include "Logging.h"
#include "MapCatalog.h"
#include "MapInstanceRegistry.h"
#include "MapRuntime.h"
#include "PlacementStore.h"
#include "PublicError.h"

#include <memory>
#include <mutex>
#include <vector>

namespace gamelogic_internal {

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

}  // namespace gamelogic_internal

bool GameLogic::BuildFullStateSnapshot(uint64_t player_id, game::FullStateSnapshotRsp *out) {
    return BuildFullStateSnapshot(player_id, 0, out);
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
        gamelogic_internal::AppendLiveMonstersToSnapshot(view.map_instance_id, fs_tpl,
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
