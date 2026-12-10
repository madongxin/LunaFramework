/**
 * @file GatewayEnterMapScene.cpp
 * @brief Gateway 场景扩展命令编排：查分线（QueryMapLines）、建副本（CreateDungeon）、切分线（SwitchLine）、
 *        满员排队（EnqueueMap）与传送门切图（InteractPortal）。
 *
 * 执行模型：
 * - 同步编排函数运行在 RpcOffloadPool 线程；
 * - 与主 EnterMap 不同，本文件所有异步入口均通过 LaunchSceneOffloadThenSerialDone 驱动，
 *   完成回调经 PlayerSerialQueue::CompleteAsyncInFlight 回到玩家串行队列后再写连接，确保顺序语义；
 * - 是否在摘流期拒绝以及成功后是否更新粘性路由，统一由入站 BeginBoundMapOrchestration 决定。
 */
#include "GatewayEnterMapOrchestrator.h"

#include "GatewayLogicClient.h"
#include "GatewaySceneClient.h"
#include "GatewayIdentity.h"
#include "Logging.h"
#include "PacketTiming.h"
#include "LoginAdmission.h"
#include "MapCatalog.h"
#include "MapLineView.h"
#include "PlacementStore.h"
#include "PlayerSerialQueue.h"
#include "ProtoFraming.h"
#include "PublicError.h"
#include "RpcOffloadPool.h"
#include "SceneKind.h"
#include "SessionStore.h"
#include "game.pb.h"
#include "session.pb.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <utility>

#include "GatewayEnterMapInternal.h"

namespace gameproto {

namespace {

/// 场景类异步卸载任务上下文载体。
struct SceneOffloadHolder {
    SessionHandle sticky;      ///< 发起命令时的连接粘性路由快照
    std::string payload;       ///< 原始入站请求 protobuf 载荷
    uint64_t shard_key = 0;    ///< 玩家串行队列分片键（player_id）
    GatewayEnterMapDone done;  ///< 最终在玩家串行队列中触发的完成回调
};

/**
 * @brief 通用场景卸载模板：占住玩家串行槽位 → 在 RpcOffloadPool 跑 work → 回到玩家串行队列触发 done。
 *
 * 若 RpcOffloadPool 队列已满，立即 ClearAsyncInFlight 并返回 false（由调用方回 Overloaded）。
 */
template <typename Work>
bool LaunchSceneOffloadThenSerialDone(const SessionHandle &sticky, const std::string &request_payload,
                                      GatewayEnterMapDone done, Work work) {
    if (!done)
        return false;
    const uint64_t shard_key = sticky.player_id;
    PlayerSerialQueue::Instance().MarkAsyncInFlight(shard_key);
    std::shared_ptr<SceneOffloadHolder> h = std::make_shared<SceneOffloadHolder>();
    h->sticky = sticky;
    h->payload = request_payload;
    h->shard_key = shard_key;
    h->done = std::move(done);
    if (!RpcOffloadPool::Instance().TryPost([h, work]() {
            std::string out;
            SessionHandle route = h->sticky;
            const bool ok = work(h->sticky, h->payload, &out, &route);
            if (!PlayerSerialQueue::Instance().CompleteAsyncInFlight(
                    h->shard_key,
                    [h, ok, out = std::move(out), route = std::move(route)]() mutable {
                        h->done(ok, std::move(out), std::move(route));
                    })) {
                (void)ok;
            }
        })) {
        PlayerSerialQueue::Instance().ClearAsyncInFlight(shard_key);
        return false;
    }
    return true;
}

}  // namespace

// ===========================================================================
// 1. 查分线（QueryMapLines）
// ===========================================================================

/**
 * @brief 同步查询地图分线列表（优先 Session RPC，不可用时回落本地 PlacementStore）。
 * @note 只读查询，不修改玩家粘性路由。
 */
bool OrchestrateGatewayQueryMapLines(const SessionHandle &sticky,
                                     const std::string &request_payload,
                                     std::string *response_frame) {
    game::GameRequest req;
    if (!req.ParseFromString(request_payload) || !req.has_query_map_lines()) {
        game::GameResponse rsp;
        rsp.set_ok(false);
        rsp.set_message("invalid query_map_lines");
        rsp.set_error_code(gameproto::kErrInvalidArgument);
        std::string raw;
        return rsp.SerializeToString(&raw) && EncodeFrame(raw, response_frame);
    }
    const auto &q = req.query_map_lines();
    game::GameResponse rsp;
    rsp.set_seq(req.seq());
    auto *body = rsp.mutable_query_map_lines();
    body->set_map_template_id(q.map_template_id());
    sess::QueryMapLinesRequest sreq;
    sreq.set_realm_id(MapLineView::EffectiveRealm(q.realm_id()));
    sreq.set_map_template_id(q.map_template_id());
    sess::QueryMapLinesResponse srsp;
    bool ok = false;
    if (GatewaySceneClient::Instance().ready()) {
        ok = GatewaySceneClient::Instance().QueryMapLines(sreq, &srsp) && srsp.ok();
    } else if (PlacementStore::Instance().Available()) {
        std::vector<MapLineInfo> rows;
        ok = PlacementStore::Instance().ListLines(MapLineView::EffectiveRealm(q.realm_id()),
                                                  q.map_template_id(), &rows);
        srsp.set_ok(ok);
        srsp.set_message(ok ? "ok" : "list failed");
        MapScenePolicy pol;
        if (MapCatalog::Instance().GetScenePolicy(q.map_template_id(), &pol))
            srsp.set_kind(SceneKindToString(pol.kind));
        else
            srsp.set_kind("LEGACY_POOL");
        for (const auto &r : rows)
            MapLineView::CopyLine(r, srsp.add_lines());
    }
    if (!ok) {
        rsp.set_ok(false);
        body->set_ok(false);
        body->set_message(srsp.message().empty() ? "query map lines failed" : srsp.message());
        body->set_error_code(srsp.error_code().empty() ? gameproto::kErrDependencyUnavailable
                                                       : srsp.error_code());
        rsp.set_message(body->message());
        gameproto::PromotePublicError(&rsp, 0);
        std::string raw;
        return rsp.SerializeToString(&raw) && EncodeFrame(raw, response_frame);
    }
    body->set_ok(true);
    body->set_message("ok");
    body->set_kind(srsp.kind());
    for (int i = 0; i < srsp.lines_size(); ++i)
        *body->add_lines() = srsp.lines(i);
    rsp.set_ok(true);
    rsp.set_message("ok");
    gameproto::PromotePublicError(&rsp, 0);
    (void)sticky;
    std::string raw;
    return rsp.SerializeToString(&raw) && EncodeFrame(raw, response_frame);
}

/** 异步查分线入口：在 offload 执行并记录 RPC 耗时，随后经玩家串行队列回调 done。 */
bool BeginOrchestrateGatewayQueryMapLines(const SessionHandle &sticky,
                                          const std::string &request_payload,
                                          GatewayEnterMapDone done) {
    return LaunchSceneOffloadThenSerialDone(
        sticky, request_payload, std::move(done),
        [](const SessionHandle &who, const std::string &payload, std::string *out, SessionHandle *) {
            const std::chrono::steady_clock::time_point rpc_t0 = std::chrono::steady_clock::now();
            const bool ok = OrchestrateGatewayQueryMapLines(who, payload, out);
            NotePktStage("query_lines", "rpc",
                         std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - rpc_t0)
                             .count(),
                         who.connection_id, who.player_id, 0, 0, 0);
            return ok;
        });
}

// ===========================================================================
// 2. 建副本（CreateDungeon）
// ===========================================================================

/**
 * @brief 同步向 Session/Placement 申请创建副本实例并返回 instance_id / owner / member 列表。
 *
 * 若请求设置了 preferred_keep_logic，则尽量分配到玩家当前所在的 GameLogic 以减少跨节点迁移；
 * 本步骤只建实例不改粘性路由，玩家实际进入副本需后续再发 EnterMap。
 */
bool OrchestrateGatewayCreateDungeon(const SessionHandle &sticky,
                                     const std::string &request_payload,
                                     std::string *response_frame) {
    game::GameRequest req;
    if (!req.ParseFromString(request_payload) || !req.has_create_dungeon()) {
        game::GameResponse rsp;
        rsp.set_ok(false);
        rsp.set_message("invalid create_dungeon");
        rsp.set_error_code(gameproto::kErrInvalidArgument);
        std::string raw;
        return rsp.SerializeToString(&raw) && EncodeFrame(raw, response_frame);
    }
    const auto &q = req.create_dungeon();
    game::GameResponse rsp;
    rsp.set_seq(req.seq());
    auto *body = rsp.mutable_create_dungeon();
    body->set_map_template_id(q.map_template_id());
    sess::CreateDungeonRequest sreq;
    sreq.set_realm_id(MapLineView::EffectiveRealm(q.realm_id()));
    sreq.set_map_template_id(q.map_template_id());
    sreq.set_player_id(q.player_id() != 0 ? q.player_id() : sticky.player_id);
    sreq.set_operation_id(q.operation_id());
    for (int i = 0; i < q.member_player_ids_size(); ++i)
        sreq.add_member_player_ids(q.member_player_ids(i));
    if (q.preferred_keep_logic() && !sticky.gamelogic_instance_id.empty())
        sreq.set_preferred_owner(sticky.gamelogic_instance_id);
    MapScenePolicy pol;
    if (MapCatalog::Instance().GetScenePolicy(q.map_template_id(), &pol) &&
        pol.kind == SceneKind::Dungeon) {
        sreq.set_soft_cap(pol.soft_cap);
        sreq.set_hard_cap(pol.hard_cap);
        sreq.set_empty_close_delay(pol.empty_close_delay);
    }
    sess::CreateDungeonResponse srsp;
    bool ok = false;
    if (GatewaySceneClient::Instance().ready()) {
        ok = GatewaySceneClient::Instance().CreateDungeon(sreq, &srsp) && srsp.ok();
    } else if (PlacementStore::Instance().Available()) {
        CreateDungeonInput in;
        in.realm_id = sreq.realm_id();
        in.map_template_id = sreq.map_template_id();
        in.player_id = sreq.player_id();
        in.operation_id = sreq.operation_id();
        in.preferred_owner = sreq.preferred_owner();
        in.soft_cap = sreq.soft_cap();
        in.hard_cap = sreq.hard_cap();
        in.empty_close_delay = sreq.empty_close_delay();
        for (int i = 0; i < sreq.member_player_ids_size(); ++i)
            in.member_player_ids.push_back(sreq.member_player_ids(i));
        CreateDungeonResult result;
        ok = PlacementStore::Instance().CreateDungeon(in, &result) && result.ok;
        srsp.set_ok(ok);
        srsp.set_message(ok ? "ok" : result.message);
        srsp.set_error_code(result.error_code);
        if (ok) {
            auto *p = srsp.mutable_placement();
            p->set_map_template_id(result.placement.map_template_id);
            p->set_map_instance_id(result.placement.map_instance_id);
            p->set_owner_logic_server_id(result.placement.owner_logic_server_id);
            p->set_owner_epoch(result.placement.owner_epoch);
            p->set_route_version(result.placement.route_version);
            for (uint64_t pid : result.member_player_ids)
                srsp.add_member_player_ids(pid);
        }
    }
    if (!ok) {
        rsp.set_ok(false);
        body->set_ok(false);
        body->set_message(srsp.message().empty() ? "create dungeon failed" : srsp.message());
        body->set_error_code(srsp.error_code().empty() ? gameproto::kErrDependencyUnavailable
                                                       : srsp.error_code());
        rsp.set_message(body->message());
        gameproto::PromotePublicError(&rsp, 0);
        std::string raw;
        return rsp.SerializeToString(&raw) && EncodeFrame(raw, response_frame);
    }
    body->set_ok(true);
    body->set_message("ok");
    if (srsp.has_placement()) {
        const auto &p = srsp.placement();
        body->set_map_template_id(p.map_template_id());
        body->set_map_instance_id(p.map_instance_id());
        body->set_gamelogic_instance_id(p.owner_logic_server_id());
        body->set_owner_epoch(p.owner_epoch());
        body->set_route_version(p.route_version());
    }
    for (int i = 0; i < srsp.member_player_ids_size(); ++i)
        body->add_member_player_ids(srsp.member_player_ids(i));
    rsp.set_ok(true);
    rsp.set_message("ok");
    LOG_INFO << "CREATE_DUNGEON_RSP ok=true player=" << sreq.player_id()
             << " template=" << body->map_template_id() << " instance=" << body->map_instance_id()
             << " owner=" << body->gamelogic_instance_id() << " epoch=" << body->owner_epoch()
             << " route=" << body->route_version()
             << " members_n=" << body->member_player_ids_size();
    gameproto::PromotePublicError(&rsp, 0);
    std::string raw;
    return rsp.SerializeToString(&raw) && EncodeFrame(raw, response_frame);
}

/** 异步建副本入口：offload 执行后经玩家串行队列回调 done。 */
bool BeginOrchestrateGatewayCreateDungeon(const SessionHandle &sticky,
                                          const std::string &request_payload,
                                          GatewayEnterMapDone done) {
    return LaunchSceneOffloadThenSerialDone(
        sticky, request_payload, std::move(done),
        [](const SessionHandle &who, const std::string &payload, std::string *out, SessionHandle *) {
            return OrchestrateGatewayCreateDungeon(who, payload, out);
        });
}

// ===========================================================================
// 3. 切分线（SwitchLine）
// ===========================================================================

/**
 * @brief 同步切分线编排：Placement 换线占位 → 内部构造 EnterMapReq 走主进图编排 → 转为 SwitchLineRsp。
 *
 * 失败补偿：若目标分线进图失败，调用 PlacementStore::ReleaseByPlayer 释放新分线占位防止名额泄漏；
 * 成功时通过 route_out 返回最新 Logic/Map 路由，由调用方写回 GatewayConnRegistry。
 */
bool OrchestrateGatewaySwitchLine(const SessionHandle &sticky, const std::string &request_payload,
                                  std::string *response_frame, SessionHandle *route_out) {
    if (route_out)
        *route_out = sticky;
    game::GameRequest req;
    if (!req.ParseFromString(request_payload) || !req.has_switch_line()) {
        game::GameResponse rsp;
        rsp.set_ok(false);
        rsp.set_message("invalid switch_line");
        rsp.set_error_code(gameproto::kErrInvalidArgument);
        std::string raw;
        return rsp.SerializeToString(&raw) && EncodeFrame(raw, response_frame);
    }
    const auto &sw = req.switch_line();
    auto fail = [&](const std::string &msg, const std::string &code) {
        game::GameResponse rsp;
        rsp.set_seq(req.seq());
        rsp.set_ok(false);
        rsp.set_message(msg);
        rsp.set_error_code(code);
        auto *body = rsp.mutable_switch_line();
        body->set_ok(false);
        body->set_message(msg);
        body->set_error_code(code);
        gameproto::PromotePublicError(&rsp, 0);
        std::string raw;
        return rsp.SerializeToString(&raw) && EncodeFrame(raw, response_frame);
    };
    if (sticky.player_id == 0 || sticky.fence_token.empty())
        return fail("unauthenticated_or_no_route", gameproto::kErrUnauthenticated);
    if (sw.line_no() == 0 || sw.map_template_id() == 0)
        return fail("line_no and map_template_id required", gameproto::kErrInvalidArgument);

    // 步骤 1：向 Session/Placement 申请切换分线名额并获取目标 map_instance_id。
    const uint32_t realm = MapLineView::EffectiveRealm(sw.realm_id());
    sess::SwitchLineRequest sreq;
    sreq.set_realm_id(realm);
    sreq.set_map_template_id(sw.map_template_id());
    sreq.set_player_id(sw.player_id() != 0 ? sw.player_id() : sticky.player_id);
    sreq.set_line_no(sw.line_no());
    sreq.set_operation_id(sw.operation_id());
    MapScenePolicy pol;
    if (MapCatalog::Instance().GetScenePolicy(sw.map_template_id(), &pol) &&
        pol.kind == SceneKind::Line) {
        sreq.set_soft_cap(pol.soft_cap);
        sreq.set_hard_cap(pol.hard_cap);
    }
    sess::SwitchLineResponse srsp;
    bool ok = false;
    if (GatewaySceneClient::Instance().ready()) {
        ok = GatewaySceneClient::Instance().SwitchLine(sreq, &srsp) && srsp.ok();
    } else if (PlacementStore::Instance().Available()) {
        SwitchLineInput in;
        in.realm_id = sreq.realm_id();
        in.map_template_id = sreq.map_template_id();
        in.player_id = sreq.player_id();
        in.line_no = sreq.line_no();
        in.operation_id = sreq.operation_id();
        in.soft_cap = sreq.soft_cap();
        in.hard_cap = sreq.hard_cap();
        ResolveOrCreateResult result;
        ok = PlacementStore::Instance().SwitchLine(in, &result) && result.ok;
        srsp.set_ok(ok);
        srsp.set_message(ok ? "ok" : result.message);
        srsp.set_error_code(result.error_code);
        if (ok) {
            auto *p = srsp.mutable_placement();
            p->set_map_template_id(result.placement.map_template_id);
            p->set_map_instance_id(result.placement.map_instance_id);
            p->set_owner_logic_server_id(result.placement.owner_logic_server_id);
            p->set_owner_epoch(result.placement.owner_epoch);
            p->set_route_version(result.placement.route_version);
            p->set_kind(result.placement.kind);
            p->set_line_no(result.placement.line_no);
            p->set_occupancy(result.occupancy);
            p->set_soft_cap(result.placement.soft_cap);
            p->set_hard_cap(result.placement.hard_cap);
            srsp.set_occupancy(result.occupancy);
        }
    }
    if (!ok) {
        LOG_WARN << "SwitchLine placement fail player=" << sreq.player_id()
                 << " tpl=" << sreq.map_template_id() << " req_line=" << sw.line_no()
                 << " realm=" << realm << " req_realm=" << sw.realm_id()
                 << " code=" << srsp.error_code() << " msg=" << srsp.message();
        return fail(srsp.message().empty() ? "switch line failed" : srsp.message(),
                    srsp.error_code().empty() ? gameproto::kErrDependencyUnavailable
                                              : srsp.error_code());
    }
    LOG_INFO << "SwitchLine placement ok player=" << sreq.player_id()
             << " tpl=" << sreq.map_template_id() << " req_line=" << sw.line_no()
             << " -> inst=" << srsp.placement().map_instance_id()
             << " owner=" << srsp.placement().owner_logic_server_id();

    // 步骤 2：复用 OrchestrateGatewayEnterMap 完成跨 Logic 迁移或同 Logic 切图。
    game::GameRequest enter;
    enter.set_seq(req.seq());
    enter.set_session_token(req.session_token());
    auto *e = enter.mutable_enter_map();
    e->set_player_id(sreq.player_id());
    e->set_realm_id(realm);
    e->set_map_template_id(sreq.map_template_id());
    e->set_map_instance_id(srsp.placement().map_instance_id());
    const std::string enter_op =
        sw.operation_id().empty()
            ? ("switch-enter:" + std::to_string(sreq.player_id()) + ":" +
               std::to_string(sreq.map_template_id()) + ":L" + std::to_string(sw.line_no()))
            : (sw.operation_id() + ":enter");
    e->set_operation_id(enter_op);
    e->set_line_no(sw.line_no());
    std::string enter_payload;
    if (!enter.SerializeToString(&enter_payload))
        return fail("serialize enter_map failed", gameproto::kErrInternal);
    std::string enter_frame;
    SessionHandle enter_sticky = sticky;
    // Gateway 上缓存的 route_version 常是 Placement 实例 rv，与 Session Redis 不一致，
    // 跨 Logic 切线 BeginTransfer 会 STALE_ROUTE。切线已持 fence，让 Session 以当前 rv 为准。
    enter_sticky.route_version = 0;
    SessionHandle route = enter_sticky;
    const bool entered =
        OrchestrateGatewayEnterMap(enter_sticky, enter_payload, &enter_frame, &route);
    if (route_out)
        *route_out = route;

    // 步骤 3：将 EnterMapRsp 解包转换为客户端期望的 SwitchLineRsp。
    std::string buf = enter_frame;
    std::string payload;
    game::GameResponse gr;
    if (DecodeOneFrame(&buf, &payload) == FrameDecodeResult::Complete &&
        gr.ParseFromString(payload)) {
        game::GameResponse out;
        out.set_seq(req.seq());
        out.set_ok(gr.ok());
        out.set_message(gr.message());
        out.set_error_code(gr.error_code());
        auto *body = out.mutable_switch_line();
        if (gr.has_enter_map()) {
            const auto &em = gr.enter_map();
            body->set_ok(em.ok());
            body->set_message(em.message());
            body->set_error_code(em.error_code());
            body->set_map_template_id(em.map_template_id());
            body->set_map_instance_id(em.map_instance_id());
            body->set_gamelogic_instance_id(em.gamelogic_instance_id());
            body->set_owner_epoch(em.owner_epoch());
            body->set_route_version(em.route_version());
            body->set_kind(em.kind().empty() ? srsp.placement().kind() : em.kind());
            body->set_line_no(em.line_no() != 0 ? em.line_no() : srsp.placement().line_no());
            body->set_occupancy(em.occupancy() != 0 ? em.occupancy() : srsp.occupancy());
            body->set_soft_cap(em.soft_cap() != 0 ? em.soft_cap() : srsp.placement().soft_cap());
            body->set_hard_cap(em.hard_cap() != 0 ? em.hard_cap() : srsp.placement().hard_cap());
            *body->mutable_spawn_position() = em.spawn_position();
            body->set_spawn_yaw(em.spawn_yaw());
            *body->mutable_self() = em.self();
            for (int i = 0; i < em.aoi_snapshot_size(); ++i)
                *body->add_aoi_snapshot() = em.aoi_snapshot(i);
            for (int i = 0; i < em.lines_size(); ++i)
                *body->add_lines() = em.lines(i);
            if (body->lines_size() == 0 && body->kind() == "LINE")
                MapLineView::FillLines(realm, sw.map_template_id(), body->mutable_lines());
        } else {
            body->set_ok(false);
            body->set_message(gr.message());
            body->set_error_code(gr.error_code());
        }
        if (!entered || !gr.ok()) {
            LOG_WARN << "SwitchLine enter fail player=" << sreq.player_id()
                     << " line=" << sw.line_no() << " entered=" << entered
                     << " code=" << out.error_code() << " msg=" << out.message();
            if (PlacementStore::Instance().Available())
                PlacementStore::Instance().ReleaseByPlayer(sreq.player_id());
        }
        gameproto::PromotePublicError(&out, 0);
        std::string raw;
        return out.SerializeToString(&raw) && EncodeFrame(raw, response_frame) && entered &&
               gr.ok();
    }
    LOG_WARN << "SwitchLine enter undecodable player=" << sreq.player_id()
             << " line=" << sw.line_no() << " entered=" << entered
             << " frame_len=" << enter_frame.size();
    if (PlacementStore::Instance().Available())
        PlacementStore::Instance().ReleaseByPlayer(sreq.player_id());
    return fail("switch_line enter failed",
                entered ? gameproto::kErrInternal : gameproto::kErrDependencyUnavailable);
}

/** 异步切分线入口：offload 执行后经玩家串行队列回调 done，成功由上层写回粘性路由。 */
bool BeginOrchestrateGatewaySwitchLine(const SessionHandle &sticky,
                                       const std::string &request_payload,
                                       GatewayEnterMapDone done) {
    return LaunchSceneOffloadThenSerialDone(
        sticky, request_payload, std::move(done),
        [](const SessionHandle &who, const std::string &payload, std::string *out,
           SessionHandle *route) {
            return OrchestrateGatewaySwitchLine(who, payload, out, route);
        });
}

// ===========================================================================
// 4. 满员排队（EnqueueMap）
// ===========================================================================

/** 同步满员排队编排：向 Session/Placement 取号或查询排位状态，不改变玩家粘性路由。 */
bool OrchestrateGatewayEnqueueMap(const SessionHandle &sticky, const std::string &request_payload,
                                  std::string *response_frame) {
    game::GameRequest req;
    if (!req.ParseFromString(request_payload) || !req.has_enqueue_map()) {
        game::GameResponse rsp;
        rsp.set_ok(false);
        rsp.set_message("invalid enqueue_map");
        rsp.set_error_code(gameproto::kErrInvalidArgument);
        std::string raw;
        return rsp.SerializeToString(&raw) && EncodeFrame(raw, response_frame);
    }
    const auto &q = req.enqueue_map();
    game::GameResponse rsp;
    rsp.set_seq(req.seq());
    auto *body = rsp.mutable_enqueue_map();
    sess::EnqueueMapRequest sreq;
    sreq.set_realm_id(MapLineView::EffectiveRealm(q.realm_id()));
    sreq.set_map_template_id(q.map_template_id());
    sreq.set_player_id(q.player_id() != 0 ? q.player_id() : sticky.player_id);
    sreq.set_line_no(q.line_no());
    sreq.set_queue_token(q.queue_token());
    MapScenePolicy pol;
    if (MapCatalog::Instance().GetScenePolicy(q.map_template_id(), &pol))
        sreq.set_hard_cap(pol.hard_cap);
    sess::EnqueueMapResponse srsp;
    bool ok = false;
    if (GatewaySceneClient::Instance().ready()) {
        ok = GatewaySceneClient::Instance().EnqueueMap(sreq, &srsp) && srsp.ok();
    } else if (PlacementStore::Instance().Available()) {
        EnqueueMapInput in;
        in.realm_id = sreq.realm_id();
        in.map_template_id = sreq.map_template_id();
        in.player_id = sreq.player_id();
        in.line_no = sreq.line_no();
        in.queue_token = sreq.queue_token();
        in.hard_cap = sreq.hard_cap();
        EnqueueMapResult result;
        ok = PlacementStore::Instance().EnqueueMap(in, &result) && result.ok;
        srsp.set_ok(ok);
        srsp.set_message(ok ? "ok" : result.message);
        srsp.set_error_code(result.error_code);
        srsp.set_queue_token(result.queue_token);
        srsp.set_queue_position(result.queue_position);
        srsp.set_queue_length(result.queue_length);
        srsp.set_line_no(result.line_no);
        srsp.set_ready(result.ready);
    }
    if (!ok) {
        rsp.set_ok(false);
        body->set_ok(false);
        body->set_message(srsp.message().empty() ? "enqueue map failed" : srsp.message());
        body->set_error_code(srsp.error_code().empty() ? gameproto::kErrDependencyUnavailable
                                                       : srsp.error_code());
        rsp.set_message(body->message());
        gameproto::PromotePublicError(&rsp, 0);
        std::string raw;
        return rsp.SerializeToString(&raw) && EncodeFrame(raw, response_frame);
    }
    body->set_ok(true);
    body->set_message("ok");
    body->set_queue_token(srsp.queue_token());
    body->set_queue_position(srsp.queue_position());
    body->set_queue_length(srsp.queue_length());
    body->set_line_no(srsp.line_no());
    body->set_ready(srsp.ready());
    rsp.set_ok(true);
    rsp.set_message("ok");
    gameproto::PromotePublicError(&rsp, 0);
    (void)sticky;
    std::string raw;
    return rsp.SerializeToString(&raw) && EncodeFrame(raw, response_frame);
}

/** 异步满员排队入口：offload 执行后经玩家串行队列回调 done。 */
bool BeginOrchestrateGatewayEnqueueMap(const SessionHandle &sticky,
                                       const std::string &request_payload,
                                       GatewayEnterMapDone done) {
    return LaunchSceneOffloadThenSerialDone(
        sticky, request_payload, std::move(done),
        [](const SessionHandle &who, const std::string &payload, std::string *out, SessionHandle *) {
            return OrchestrateGatewayEnqueueMap(who, payload, out);
        });
}

// ===========================================================================
// 5. 传送门交互（InteractPortal）
// ===========================================================================

/**
 * @brief 同步传送门切图编排：
 *   1. 将 interact_portal 转发到玩家当前 GameLogic，校验玩家是否在图、传送门存在且距离合法，并取出目标模板 ID；
 *   2. 若目标地图是 Dungeon 类型，先调用 CreateDungeon 分配独立副本实例；
 *   3. 释放原地图占位（ReleaseByPlayer），构造 EnterMapReq 复用 OrchestrateGatewayEnterMap 进入目标图；
 *   4. 将 EnterMapRsp 转换包装为 InteractPortalRsp，并通过 route_out 返回最新路由。
 */
bool OrchestrateGatewayInteractPortal(const SessionHandle &sticky,
                                      const std::string &request_payload,
                                      std::string *response_frame, SessionHandle *route_out) {
    if (route_out)
        *route_out = sticky;
    game::GameRequest req;
    if (!req.ParseFromString(request_payload) || !req.has_interact_portal()) {
        game::GameResponse rsp;
        rsp.set_ok(false);
        rsp.set_message("invalid interact_portal");
        rsp.set_error_code(gameproto::kErrInvalidArgument);
        auto *body = rsp.mutable_interact_portal();
        body->set_ok(false);
        body->set_message(rsp.message());
        body->set_error_code(gameproto::kErrInvalidArgument);
        gameproto::PromotePublicError(&rsp, 0);
        std::string raw;
        return rsp.SerializeToString(&raw) && EncodeFrame(raw, response_frame);
    }
    const auto &q = req.interact_portal();
    auto fail = [&](const std::string &msg, const std::string &code) {
        game::GameResponse rsp;
        rsp.set_seq(req.seq());
        rsp.set_ok(false);
        rsp.set_message(msg);
        rsp.set_error_code(code.empty() ? gameproto::kErrInternal : code);
        auto *body = rsp.mutable_interact_portal();
        body->set_ok(false);
        body->set_message(msg);
        body->set_error_code(rsp.error_code());
        body->set_portal_id(q.portal_id());
        gameproto::PromotePublicError(&rsp, 0);
        std::string raw;
        return rsp.SerializeToString(&raw) && EncodeFrame(raw, response_frame);
    };
    if (q.portal_id().empty())
        return fail("portal_id required", gameproto::kErrInvalidArgument);
    if (sticky.map_instance_id == 0 || sticky.gamelogic_instance_id.empty())
        return fail("not on map", gameproto::kErrNotOnMap);

    // 步骤 1：发往当前权威 GameLogic 校验传送门合法性与玩家触发距离。
    glrpc::ClientCommand cmd;
    cmd.set_request_id(sticky.connection_id);
    cmd.set_player_id(sticky.player_id);
    cmd.set_session_id(sticky.session_id);
    cmd.set_fence_token(sticky.fence_token);
    cmd.set_gamelogic_instance_id(sticky.gamelogic_instance_id);
    cmd.set_map_instance_id(sticky.map_instance_id);
    cmd.set_map_owner_epoch(sticky.owner_epoch);
    cmd.set_route_version(sticky.route_version);
    cmd.set_generation(sticky.generation);
    cmd.set_payload(request_payload);
    cmd.set_message_type("interact_portal");
    cmd.set_client_seq(req.seq());
    cmd.set_deadline_ms(3000);
    glrpc::CommandResult validated;
    if (!GatewayLogicClient::Instance().Dispatch(sticky.gamelogic_instance_id, cmd, &validated) ||
        !validated.ok()) {
        if (!validated.response_frame().empty()) {
            *response_frame = validated.response_frame();
            return false;
        }
        return fail(validated.message().empty() ? "portal validate failed" : validated.message(),
                    validated.error_code().empty() ? gameproto::kErrDependencyUnavailable
                                                   : validated.error_code());
    }
    std::string vbuf = validated.response_frame();
    std::string vpayload;
    game::GameResponse vrsp;
    if (DecodeOneFrame(&vbuf, &vpayload) != FrameDecodeResult::Complete ||
        !vrsp.ParseFromString(vpayload) || !vrsp.ok() || !vrsp.has_interact_portal() ||
        !vrsp.interact_portal().ok()) {
        if (!validated.response_frame().empty()) {
            *response_frame = validated.response_frame();
            return false;
        }
        return fail("portal validate failed", gameproto::kErrInternal);
    }
    const uint64_t from_tpl = vrsp.interact_portal().from_map_template_id();
    const uint64_t to_tpl = vrsp.interact_portal().map_template_id();
    if (to_tpl == 0)
        return fail("portal destination missing", gameproto::kErrPortalUnknown);

    // 步骤 2：若目的地是副本场景，先创建单人副本实例再进图。
    auto dest = MapCatalog::Instance().Get(to_tpl);
    MapScenePolicy pol;
    const bool have_pol = MapCatalog::Instance().GetScenePolicy(to_tpl, &pol);
    uint64_t dest_instance = 0;
    if (have_pol && pol.kind == SceneKind::Dungeon) {
        sess::CreateDungeonRequest sreq;
        sreq.set_realm_id(MapLineView::EffectiveRealm(q.realm_id()));
        sreq.set_map_template_id(to_tpl);
        sreq.set_player_id(sticky.player_id);
        sreq.set_operation_id(
            q.operation_id().empty()
                ? ("portal:" + std::to_string(sticky.player_id) + ":" + q.portal_id())
                : q.operation_id());
        sreq.add_member_player_ids(sticky.player_id);
        if (!sticky.gamelogic_instance_id.empty())
            sreq.set_preferred_owner(sticky.gamelogic_instance_id);
        sreq.set_soft_cap(pol.soft_cap);
        sreq.set_hard_cap(pol.hard_cap);
        sreq.set_empty_close_delay(pol.empty_close_delay);
        sess::CreateDungeonResponse srsp;
        bool cok = false;
        if (GatewaySceneClient::Instance().ready()) {
            cok = GatewaySceneClient::Instance().CreateDungeon(sreq, &srsp) && srsp.ok();
        } else if (PlacementStore::Instance().Available()) {
            CreateDungeonInput in;
            in.realm_id = sreq.realm_id();
            in.map_template_id = sreq.map_template_id();
            in.player_id = sreq.player_id();
            in.operation_id = sreq.operation_id();
            in.preferred_owner = sreq.preferred_owner();
            in.soft_cap = sreq.soft_cap();
            in.hard_cap = sreq.hard_cap();
            in.empty_close_delay = sreq.empty_close_delay();
            in.member_player_ids.push_back(sticky.player_id);
            CreateDungeonResult result;
            cok = PlacementStore::Instance().CreateDungeon(in, &result) && result.ok;
            srsp.set_ok(cok);
            srsp.set_message(cok ? "ok" : result.message);
            srsp.set_error_code(result.error_code);
            if (cok) {
                auto *p = srsp.mutable_placement();
                p->set_map_instance_id(result.placement.map_instance_id);
                p->set_map_template_id(result.placement.map_template_id);
                p->set_owner_logic_server_id(result.placement.owner_logic_server_id);
                p->set_owner_epoch(result.placement.owner_epoch);
                p->set_route_version(result.placement.route_version);
            }
        }
        if (!cok)
            return fail(srsp.message().empty() ? "create dungeon failed" : srsp.message(),
                        srsp.error_code().empty() ? gameproto::kErrDependencyUnavailable
                                                  : srsp.error_code());
        dest_instance = srsp.placement().map_instance_id();
        if (dest_instance == 0)
            return fail("create dungeon missing instance", gameproto::kErrInternal);
    }

    // 步骤 3：释放旧图占位并复用 OrchestrateGatewayEnterMap 进入目标地图。
    if (PlacementStore::Instance().Available())
        PlacementStore::Instance().ReleaseByPlayer(sticky.player_id);

    game::GameRequest enter;
    enter.set_seq(req.seq());
    enter.set_session_token(req.session_token());
    auto *e = enter.mutable_enter_map();
    e->set_player_id(sticky.player_id);
    e->set_realm_id(MapLineView::EffectiveRealm(q.realm_id()));
    e->set_map_template_id(to_tpl);
    e->set_map_instance_id(dest_instance);
    e->set_operation_id(
        q.operation_id().empty()
            ? ("portal-enter:" + std::to_string(sticky.player_id) + ":" + q.portal_id())
            : (q.operation_id() + ":enter"));
    if (q.map_data_version() != 0)
        e->set_map_data_version(q.map_data_version());
    else if (dest)
        e->set_map_data_version(dest->data_version());
    if (!q.map_data_sha256().empty())
        e->set_map_data_sha256(q.map_data_sha256());
    else if (dest)
        e->set_map_data_sha256(dest->sha256());
    std::string enter_payload;
    if (!enter.SerializeToString(&enter_payload))
        return fail("serialize enter_map failed", gameproto::kErrInternal);
    SessionHandle enter_sticky = sticky;
    enter_sticky.route_version = 0;
    SessionHandle route = enter_sticky;
    std::string enter_frame;
    const bool entered =
        OrchestrateGatewayEnterMap(enter_sticky, enter_payload, &enter_frame, &route);
    if (route_out)
        *route_out = route;

    // 步骤 4：将 EnterMapRsp 解包转换为客户端期望的 InteractPortalRsp。
    std::string buf = enter_frame;
    std::string payload;
    game::GameResponse gr;
    if (DecodeOneFrame(&buf, &payload) == FrameDecodeResult::Complete &&
        gr.ParseFromString(payload)) {
        game::GameResponse out;
        out.set_seq(req.seq());
        out.set_ok(gr.ok());
        out.set_message(gr.message());
        out.set_error_code(gr.error_code());
        auto *body = out.mutable_interact_portal();
        body->set_portal_id(q.portal_id());
        body->set_from_map_template_id(from_tpl);
        if (gr.has_enter_map()) {
            const auto &em = gr.enter_map();
            body->set_ok(em.ok());
            body->set_message(em.message());
            body->set_error_code(em.error_code());
            body->set_map_template_id(em.map_template_id());
            body->set_map_instance_id(em.map_instance_id());
            body->set_gamelogic_instance_id(em.gamelogic_instance_id());
            body->set_owner_epoch(em.owner_epoch());
            body->set_route_version(em.route_version());
            *body->mutable_spawn_position() = em.spawn_position();
            body->set_spawn_yaw(em.spawn_yaw());
            body->set_map_data_version(em.map_data_version());
            body->set_map_data_sha256(em.map_data_sha256());
            *body->mutable_self() = em.self();
            for (int i = 0; i < em.aoi_snapshot_size(); ++i)
                *body->add_aoi_snapshot() = em.aoi_snapshot(i);
            body->set_kind(em.kind());
            body->set_line_no(em.line_no());
            body->set_occupancy(em.occupancy());
            body->set_soft_cap(em.soft_cap());
            body->set_hard_cap(em.hard_cap());
        } else {
            body->set_ok(false);
            body->set_message(gr.message());
            body->set_error_code(gr.error_code());
        }
        if (!entered || !gr.ok()) {
            LOG_WARN << "InteractPortal enter fail player=" << sticky.player_id
                     << " portal=" << q.portal_id() << " code=" << out.error_code();
        }
        gameproto::PromotePublicError(&out, 0);
        std::string raw;
        return out.SerializeToString(&raw) && EncodeFrame(raw, response_frame) && entered &&
               gr.ok();
    }
    return fail("portal enter failed",
                entered ? gameproto::kErrInternal : gameproto::kErrDependencyUnavailable);
}

/** 异步传送门切图入口：offload 执行后经玩家串行队列回调 done，成功由上层写回粘性路由。 */
bool BeginOrchestrateGatewayInteractPortal(const SessionHandle &sticky,
                                           const std::string &request_payload,
                                           GatewayEnterMapDone done) {
    return LaunchSceneOffloadThenSerialDone(
        sticky, request_payload, std::move(done),
        [](const SessionHandle &who, const std::string &payload, std::string *out,
           SessionHandle *route) {
            return OrchestrateGatewayInteractPortal(who, payload, out, route);
        });
}

}  // namespace gameproto
