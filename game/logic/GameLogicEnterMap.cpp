/**
 * @file GameLogicEnterMap.cpp
 * @brief 入图归属解析、路由更新、占位及失败回滚。
 */

#include "GameLogicInternal.h"
#include "FormalMode.h"
#include "ForwardMetaContext.h"
#include "Logging.h"
#include "MapCatalog.h"
#include "MapInstanceRegistry.h"
#include "MapLineView.h"
#include "MapPlacement.h"
#include "MapRuntime.h"
#include "MapStaticData.h"
#include "PlacementAuthority.h"
#include "SceneKind.h"
#include "SessionRpcClient.h"
#include "SessionStore.h"
#include "session.pb.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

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
