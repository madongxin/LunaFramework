/**
 * @file GatewayEnterMapInternal.cpp
 * @brief 进图与场景编排共用的内部辅助实现：错误帧编码、场景策略填充、目标实例解析、迁移中止与回包兜底。
 */
#include "GatewayEnterMapOrchestrator.h"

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

namespace gameproto {

namespace enter_internal {

bool FailEnter(const game::GameRequest &req, const std::string &msg, std::string *frame,
               const std::string &error_code = {});

/** 构造失败的 EnterMap 响应（同时写外层与 enter_map 子体），提升公共错误码后编码为协议帧。 */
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

/** EncodeErr 的便捷包装：写完错误帧后统一返回 false，便于编排阶段直接 early-return。 */
bool FailEnter(const game::GameRequest &req, const std::string &msg, std::string *frame,
               const std::string &error_code) {
    EncodeErr(req, msg, frame, error_code);
    return false;
}

/**
 * @brief 将地图目录中的场景策略同步到 RPC 请求（req）或本地 Placement 入参（in）。
 *
 * - LINE（分线图）：填充 soft_cap / hard_cap / max_lines（本地路径另含 min_lines / empty_close_delay）；
 * - DUNGEON（副本）：只填容量与空置关闭延时，不按分线扩缩；
 * - 目录未配置该模板时保持字段默认，回退旧池模式。
 */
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

/**
 * @brief 解析目标地图实例及其权威归属（owner_logic_server_id / map_instance_id / owner_epoch / route_version）。
 *
 * 优先走 SessionService.ResolveOrCreateMap（bRPC），单进程或测试回落本地 PlacementStore；
 * 若返回的 Placement 处于 RECOVERING / CLOSED / FROZEN / DRAINING / MIGRATING 等不可写状态则拒绝进入。
 */
bool ResolveTarget(const game::EnterMapReq &e, uint64_t player_id, std::string *owner,
                   uint64_t *map_id, uint64_t *epoch, uint64_t *placement_rv, std::string *err,
                   std::string *err_code) {
    if (GatewaySceneClient::Instance().ready()) {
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
        if (!GatewaySceneClient::Instance().ResolveOrCreateMap(req, &rsp) || !rsp.ok()) {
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
    if (PlacementStore::Instance().Available()) {
        ResolveOrCreateInput in;
        in.realm_id = MapLineView::EffectiveRealm(e.realm_id());
        in.map_template_id = e.map_template_id();
        in.map_instance_id = e.map_instance_id();
        in.player_id = player_id != 0 ? player_id : e.player_id();
        in.operation_id = e.operation_id();
        in.queue_token = e.queue_token();
        ApplyEnterMapScenePolicy(e, nullptr, &in);
        ResolveOrCreateResult result;
        if (!PlacementStore::Instance().ResolveOrCreate(in, &result) || !result.ok) {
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

/** 中止跨 Logic 迁移事务（释放 TRANSFERRING 态并回滚为原 ONLINE 路由）。 */
void AbortTransfer(uint64_t player_id, const std::string &fence, const std::string &tid,
                   const std::string &from_logic) {
    if (tid.empty())
        return;
    if (GatewaySceneClient::Instance().ready()) {
        sess::AbortPlayerTransferRequest areq;
        areq.set_player_id(player_id);
        areq.set_fence_token(fence);
        areq.set_transfer_id(tid);
        areq.set_reason("enter_map_failed");
        sess::AbortPlayerTransferResponse arsp;
        GatewaySceneClient::Instance().AbortPlayerTransfer(areq, &arsp);
    } else if (SessionStore::Instance().Available()) {
        std::string err;
        SessionStore::Instance().AbortPlayerTransfer(player_id, fence, tid, &err, nullptr);
    }
    (void)from_logic;
}

/**
 * @brief EnterMap 回包兜底校验与补帧：保证客户端一定收到 seq 匹配的 EnterMapRsp。
 *
 * - 若已有合法 EnterMapRsp 且 seq 一致则直接返回；若 seq 偏差则修正重编码；
 * - 若响应帧为空或损坏，则补造一条带原请求 seq 的失败 EnterMapRsp，避免客户端悬空等待至超时。
 */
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

/** 解码单帧响应并提取外层 GameResponse.seq（解析失败返回 0，仅用于诊断日志）。 */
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
