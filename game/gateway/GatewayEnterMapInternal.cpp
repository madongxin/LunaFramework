/**
 * @file GatewayEnterMapInternal.cpp
 * @brief 进图编排各翻译单元共用的辅助函数。从匿名命名空间原样搬出。
 */
/**
 * @file GatewayEnterMapOrchestrator.cpp
 * @brief GatewayEnterMapOrchestrator 实现
 */
#include "GatewayEnterMapOrchestrator.h"

#include "GatewayAuthClients.h"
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

namespace gameproto {

namespace enter_internal {

bool FailEnter(const game::GameRequest &req, const std::string &msg, std::string *frame,
               const std::string &error_code = {});

bool EncodeErr(const game::GameRequest &req, const std::string &msg, std::string *frame,
               const std::string &error_code = {}) {
    game::GameResponse rsp;
    rsp.set_seq(req.seq());
    rsp.set_ok(false);
    rsp.set_message(msg);
    if (!error_code.empty())
        rsp.set_error_code(error_code);
    auto *body = rsp.mutable_enter_map();
    body->set_ok(false);
    body->set_message(msg);
    if (!error_code.empty())
        body->set_error_code(error_code);
    gameproto::PromotePublicError(&rsp, 0);
    std::string raw;
    return rsp.SerializeToString(&raw) && EncodeFrame(raw, frame);
}

bool FailEnter(const game::GameRequest &req, const std::string &msg, std::string *frame,
               const std::string &error_code) {
    EncodeErr(req, msg, frame, error_code);
    return false;
}

// 分线地图带上 soft/hard cap 和最大分线数。副本只带容量，不按分线扩。目录里没有这张图就不填这些字段。
void ApplyEnterMapScenePolicy(const game::EnterMapReq &e, sess::ResolveOrCreateMapRequest *req,
                              ResolveOrCreateInput *in) {
    MapScenePolicy pol;
    const bool have = MapCatalog::Instance().GetScenePolicy(e.map_template_id(), &pol);
    const std::string kind = have ? SceneKindToString(pol.kind) : std::string();
    if (req) {
        req->set_line_no(e.line_no());
        if (!kind.empty())
            req->set_kind(kind);
        if (have && pol.kind == SceneKind::Line) {
            req->set_soft_cap(pol.soft_cap);
            req->set_hard_cap(pol.hard_cap);
            req->set_max_lines(pol.max_lines);
        } else if (have && pol.kind == SceneKind::Dungeon) {
            req->set_soft_cap(pol.soft_cap);
            req->set_hard_cap(pol.hard_cap);
        }
    }
    if (in) {
        in->line_no = e.line_no();
        in->kind = kind;
        if (have && pol.kind == SceneKind::Line) {
            in->soft_cap = pol.soft_cap;
            in->hard_cap = pol.hard_cap;
            in->max_lines = pol.max_lines;
            in->min_lines = pol.min_lines;
            in->empty_close_delay = pol.empty_close_delay;
        } else if (have && pol.kind == SceneKind::Dungeon) {
            in->soft_cap = pol.soft_cap;
            in->hard_cap = pol.hard_cap;
            in->empty_close_delay = pol.empty_close_delay;
        }
    }
}

// 向 Session 要 Owner、map、epoch。RECOVERING、CLOSED、FROZEN、DRAINING、MIGRATING 的 Placement 不把人送进去。
bool ResolveTarget(const game::EnterMapReq &e, uint64_t player_id, std::string *owner,
                   uint64_t *map_id, uint64_t *epoch, uint64_t *placement_rv, std::string *err,
                   std::string *err_code) {
    if (GatewayAuthClients::Instance().ready()) {
        sess::ResolveOrCreateMapRequest req;
        req.set_realm_id(MapLineView::EffectiveRealm(e.realm_id()));
        req.set_map_template_id(e.map_template_id());
        req.set_map_instance_id(e.map_instance_id());
        req.set_player_id(player_id != 0 ? player_id : e.player_id());
        req.set_operation_id(e.operation_id());
        req.set_public_map_capacity(0);
        req.set_queue_token(e.queue_token());
        ApplyEnterMapScenePolicy(e, &req, nullptr);
        sess::ResolveOrCreateMapResponse rsp;
        if (!GatewayAuthClients::Instance().ResolveOrCreateMap(req, &rsp) || !rsp.ok()) {
            if (err)
                *err = rsp.message().empty() ? "resolve map failed" : rsp.message();
            if (err_code)
                *err_code = rsp.error_code();
            return false;
        }
        const auto &p = rsp.placement();
        if (p.state() == "RECOVERING" || p.state() == "CLOSED" || p.state() == "FROZEN" ||
            p.state() == "DRAINING" || p.state() == "MIGRATING") {
            if (err)
                *err = "placement not ready";
            return false;
        }
        *owner = p.owner_logic_server_id();
        *map_id = p.map_instance_id();
        *epoch = p.owner_epoch();
        *placement_rv = p.route_version();
        return !owner->empty() && *map_id != 0;
    }
    IPlacementStore &placement_2 = PlacementStore::Instance();
    if (placement_2.Available()) {
        ResolveOrCreateInput in;
        in.realm_id = MapLineView::EffectiveRealm(e.realm_id());
        in.map_template_id = e.map_template_id();
        in.map_instance_id = e.map_instance_id();
        in.player_id = player_id != 0 ? player_id : e.player_id();
        in.operation_id = e.operation_id();
        in.queue_token = e.queue_token();
        ApplyEnterMapScenePolicy(e, nullptr, &in);
        ResolveOrCreateResult result;
        IPlacementStore &placement_1 = PlacementStore::Instance();
        if (!placement_1.ResolveOrCreate(in, &result) || !result.ok) {
            if (err)
                *err = result.message.empty() ? "placement resolve failed" : result.message;
            if (err_code)
                *err_code = result.error_code;
            return false;
        }
        *owner = result.placement.owner_logic_server_id;
        *map_id = result.placement.map_instance_id;
        *epoch = result.placement.owner_epoch;
        *placement_rv = result.placement.route_version;
        return !owner->empty();
    }
    if (err)
        *err = "no placement authority";
    return false;
}

void AbortTransfer(uint64_t player_id, const std::string &fence, const std::string &tid,
                   const std::string &from_logic) {
    if (tid.empty())
        return;
    ISessionStore &sessions_2 = SessionStore::Instance();
    if (GatewayAuthClients::Instance().ready()) {
        sess::AbortPlayerTransferRequest areq;
        areq.set_player_id(player_id);
        areq.set_fence_token(fence);
        areq.set_transfer_id(tid);
        areq.set_reason("enter_map_failed");
        sess::AbortPlayerTransferResponse arsp;
        GatewayAuthClients::Instance().AbortPlayerTransfer(areq, &arsp);
    } else if (sessions_2.Available()) {
        std::string err;
        ISessionStore &sessions_1 = SessionStore::Instance();
        sessions_1.AbortPlayerTransfer(player_id, fence, tid, &err, nullptr);
    }
    (void)from_logic;
}

// 客户端按请求 seq 匹配 EnterMap 回包。帧丢失或序号不对时补一帧，避免一直等到超时。
void EnsureEnterReplyFrame(const std::string &request_payload, bool ok, std::string *frame) {
    if (!frame)
        return;
    game::GameRequest req;
    const bool have_req = req.ParseFromString(request_payload) && req.has_enter_map();
    if (!frame->empty()) {
        std::string buf = *frame;
        std::string payload;
        if (DecodeOneFrame(&buf, &payload) == FrameDecodeResult::Complete) {
            game::GameResponse gr;
            if (gr.ParseFromString(payload) && gr.has_enter_map()) {
                if (!have_req || gr.seq() == req.seq())
                    return;
                gr.set_seq(req.seq());
                std::string raw;
                if (gr.SerializeToString(&raw) && EncodeFrame(raw, frame))
                    return;
            }
        }
    }
    if (!have_req)
        return;
    game::GameResponse rsp;
    rsp.set_seq(req.seq());
    rsp.set_ok(false);
    rsp.set_message(ok ? "enter_map reply missing" : "enter_map failed");
    auto *body = rsp.mutable_enter_map();
    body->set_ok(false);
    body->set_message(rsp.message());
    std::string raw;
    if (rsp.SerializeToString(&raw))
        EncodeFrame(raw, frame);
}

uint64_t FrameSeq(const std::string &frame) {
    std::string buf = frame;
    std::string payload;
    if (DecodeOneFrame(&buf, &payload) != FrameDecodeResult::Complete)
        return 0;
    game::GameResponse gr;
    if (!gr.ParseFromString(payload))
        return 0;
    return gr.seq();
}

}  // namespace enter_internal

}  // namespace gameproto
