/**
 * @file GameLogicMap.cpp
 * @brief 地图内请求处理：传送门、离图、心跳、移动与生命状态。
 */

#include "GameLogicInternal.h"
#include "AoiEvidence.h"
#include "CombatWorld.h"
#include "FormalMode.h"
#include "ForwardMetaContext.h"
#include "Logging.h"
#include "MapCatalog.h"
#include "MapInstanceRegistry.h"
#include "MapRuntime.h"
#include "MoveReplyText.h"
#include "PacketTiming.h"
#include "PlacementAuthority.h"
#include "PublicError.h"

#include <chrono>
#include <mutex>
#include <string>
#include <vector>

std::string GameLogic::LifeStateOf(uint64_t player_id) {
    auto it = profiles_.find(player_id);
    if (it == profiles_.end() || it->second.life_state().empty())
        return "ALIVE";
    return it->second.life_state();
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
    gamelogic_internal::CompactMoveReply(*rsp);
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
