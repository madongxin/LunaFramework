/**
 * @file GatewayLoginOrchestrator.cpp
 * @brief 登录、注册、重连、登出的编排。
 *
 * 同步函数会阻塞调用线程。Begin* 丢进 RpcOffloadPool，回包由 done 直接写连接，不再进玩家队列。
 * RollbackAcquiredSession 拆掉半套登录；CompensateGatewaySession 只是宽限断线；CompensateLogout 才是真登出。
 */
#include "GatewayLoginOrchestrator.h"
#include "GatewayLogoutPolicy.h"

#include "GatewayAuthClients.h"
#include "GatewayConnRegistry.h"
#include "BotLoginWave.h"
#include "Logging.h"
#include "MaintenanceGate.h"
#include "PacketTiming.h"
#include "TraceContext.h"
#include "LoginAdmission.h"
#include "PlayerSerialQueue.h"
#include "ProtoFraming.h"
#include "PublicError.h"
#include "PushReplayCache.h"
#include "RpcOffloadPool.h"
#include "SessionRpcClient.h"
#include "game.pb.h"

#include "PushReplayStore.h"
#include "session.pb.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <utility>
#include <vector>

namespace gameproto {

static bool EncodeResponse(game::GameResponse &rsp, std::string *frame, uint64_t conn_id = 0) {
    gameproto::PromotePublicError(&rsp, conn_id);
    std::string body;
    if (!rsp.SerializeToString(&body))
        return false;
    return EncodeFrame(body, frame);
}

// 登录半成品没有上一份 Session 可恢复时，把刚 Acquire 的会话真登出。不留宽限，也不是客户端 Logout。
static void CompensateLogout(uint64_t player_id, const std::string &session_id,
                             const std::string &fence) {
    sess::LogoutRequest req;
    req.set_player_id(player_id);
    req.set_session_id(session_id);
    req.set_fence_token(fence);
    sess::LogoutResponse rsp;
    if (GatewayAuthClients::Instance().LogoutV2(req, &rsp)) {
        LOG_WARN << "CompensateLogoutV2 player=" << player_id << " ok=" << rsp.ok();
        return;
    }
    if (SessionRpcClient::Instance().ready()) {
        game::LogoutReq legacy;
        legacy.set_player_id(player_id);
        legacy.set_token(fence);
        game::LogoutRsp lr;
        SessionRpcClient::Instance().Logout(legacy, &lr);
        LOG_WARN << "CompensateLogout legacy player=" << player_id << " ok=" << lr.ok();
    }
}

// Bind 成功但连接或 flow 已经换人。只 MarkDisconnected，留宽限重连，不走 Logout。
void CompensateGatewaySession(uint64_t player_id, const std::string &session_id,
                              const std::string &fence_token, uint64_t generation) {
    sess::MarkDisconnectedRequest req;
    req.set_player_id(player_id);
    req.set_session_id(session_id);
    req.set_fence_token(fence_token);
    req.set_generation(generation);
    sess::MarkDisconnectedResponse rsp;
    if (GatewayAuthClients::Instance().MarkDisconnectedV2(req, &rsp)) {
        LOG_WARN << "Compensate MarkDisconnected player=" << player_id << " ok=" << rsp.ok();
        return;
    }
    if (SessionRpcClient::Instance().ready()) {
        SessionRpcClient::Instance().MarkDisconnected(player_id, fence_token, generation);
        LOG_WARN << "Compensate MarkDisconnected rpc player=" << player_id;
    }
}

namespace {

// Login / Reconnect / Logout 步骤辅助

bool FailLoginRsp(game::GameResponse &rsp, const std::string &msg, const std::string &error_code,
                  std::string *frame, uint64_t conn_id) {
    auto *login_body = rsp.mutable_login();
    login_body->set_ok(false);
    login_body->set_message(msg);
    rsp.set_ok(false);
    rsp.set_message(msg);
    rsp.set_error_code(error_code);
    return EncodeResponse(rsp, frame, conn_id);
}

bool FailReconnectRsp(game::GameResponse &rsp, const std::string &msg, std::string *frame,
                      const std::string &error_code = {}) {
    auto *body = rsp.mutable_reconnect();
    body->set_ok(false);
    body->set_message(msg);
    rsp.set_ok(false);
    rsp.set_message(msg);
    if (!error_code.empty())
        rsp.set_error_code(error_code);
    return EncodeResponse(rsp, frame);
}

void FillRestorePreviousRequest(uint64_t player_id, const sess::AcquireSessionResponse &srsp,
                                const std::string &operation_id,
                                sess::RestorePreviousSessionRequest *rreq) {
    rreq->set_player_id(player_id);
    rreq->set_current_fence_token(srsp.fence_token());
    rreq->set_previous_fence_token(srsp.previous_fence_token());
    rreq->set_previous_session_id(srsp.previous_session_id());
    rreq->set_previous_generation(srsp.previous_generation());
    rreq->set_previous_gateway_instance_id(srsp.previous_gateway_instance_id());
    rreq->set_previous_device_id(srsp.previous_device_id());
    rreq->set_previous_gamelogic_instance_id(srsp.previous_gamelogic_instance_id());
    rreq->set_previous_map_instance_id(srsp.previous_map_instance_id());
    rreq->set_previous_map_owner_epoch(srsp.previous_map_owner_epoch());
    rreq->set_previous_route_version(srsp.previous_route_version());
    rreq->set_previous_server_id(srsp.previous_server_id());
    rreq->set_previous_login_time_sec(srsp.previous_login_time_sec());
    rreq->set_operation_id(operation_id);
}

// Acquire 之后没能 Bind：有上一份 Session 就恢复它；没有就 CompensateLogout 掉这次新建的会话。
void RollbackAcquiredSession(uint64_t player_id, const sess::AcquireSessionResponse &srsp,
                             const std::string &operation_id, bool log_bind_fail) {
    if (!srsp.previous_session_id().empty()) {
        sess::RestorePreviousSessionRequest rreq;
        FillRestorePreviousRequest(player_id, srsp, operation_id, &rreq);
        sess::RestorePreviousSessionResponse rrsp;
        GatewayAuthClients::Instance().RestorePreviousSession(rreq, &rrsp);
        if (log_bind_fail) {
            LOG_WARN << "Bind failed, restore previous player=" << player_id << " ok=" << rrsp.ok();
        }
    } else {
        CompensateLogout(player_id, srsp.session_id(), srsp.fence_token());
    }
}

void BuildAuthLoginRequest(const game::LoginReq &login, auth::LoginRequest *areq) {
    areq->set_player_id(login.player_id());
    areq->set_device_id(login.device_id());
    areq->set_server_id(login.server_id());
    areq->set_credential(login.credential());
}

void BuildAcquireSessionRequest(const std::string &gateway_instance_id, uint64_t connection_id,
                                const game::LoginReq &login, const auth::LoginResponse &arsp,
                                sess::AcquireSessionRequest *sreq) {
    sreq->set_account_id(arsp.account_id());
    sreq->set_player_id(arsp.player_id());
    sreq->set_device_id(login.device_id());
    sreq->set_server_id(login.server_id());
    sreq->set_ttl_sec(login.ttl_sec());
    sreq->set_kick_other_device(login.kick_other_device());
    sreq->set_gateway_instance_id(gateway_instance_id);
    // 同连接同登录请求的稳定幂等键：RPC 超时重试不会创建双 Session
    sreq->set_operation_id("acq:" + gateway_instance_id + ":" + std::to_string(connection_id) +
                           ":" + std::to_string(arsp.player_id()) + ":" + login.device_id());
}

void BuildLoginBindRequest(const std::string &gateway_instance_id, uint64_t connection_id,
                           uint64_t player_id, const sess::AcquireSessionResponse &srsp,
                           glrpc::BindPlayerRequest *breq) {
    breq->set_request_id(connection_id);
    breq->set_player_id(player_id);
    breq->set_session_id(srsp.session_id());
    breq->set_fence_token(srsp.fence_token());
    breq->set_gamelogic_instance_id(srsp.gamelogic_instance_id());
    breq->set_map_instance_id(srsp.map_instance_id());
    breq->set_map_owner_epoch(srsp.map_owner_epoch());
    breq->set_route_version(srsp.route_version());
    breq->set_gateway_instance_id(gateway_instance_id);
    breq->set_generation(srsp.generation());
    breq->set_idempotency_key(srsp.session_id() + ":bind");
    breq->set_trace_context(luna::TraceContext::CurrentOrGenerate("login"));
}

void NotifyLoginSessionReplaced(uint64_t player_id, const sess::AcquireSessionResponse &srsp) {
    if (srsp.previous_gateway_instance_id().empty() ||
        (srsp.previous_session_id().empty() && srsp.previous_generation() == 0))
        return;
    sess::NotifySessionReplacedRequest nreq;
    nreq.set_player_id(player_id);
    nreq.set_previous_gateway_instance_id(srsp.previous_gateway_instance_id());
    nreq.set_previous_session_id(srsp.previous_session_id());
    nreq.set_previous_generation(srsp.previous_generation());
    nreq.set_reason("SESSION_REPLACED");
    sess::NotifySessionReplacedResponse nrsp;
    GatewayAuthClients::Instance().NotifySessionReplaced(nreq, &nrsp);
}

void ApplyLoginRouteOut(GatewayLoginRoute *route_out, uint64_t player_id,
                        const sess::AcquireSessionResponse &srsp) {
    if (!route_out)
        return;
    route_out->player_id = player_id;
    route_out->session_id = srsp.session_id();
    route_out->fence_token = srsp.fence_token();
    route_out->generation = srsp.generation();
    route_out->gamelogic_instance_id = srsp.gamelogic_instance_id();
    route_out->map_instance_id = srsp.map_instance_id();
    route_out->map_owner_epoch = srsp.map_owner_epoch();
    route_out->route_version = srsp.route_version();
}

void FillLoginSuccessBody(game::GameResponse &rsp, const sess::AcquireSessionResponse &srsp,
                          const glrpc::BindPlayerResponse &brsp) {
    auto *login_body = rsp.mutable_login();
    login_body->set_ok(true);
    login_body->set_message("login ok");
    login_body->set_token(srsp.fence_token());
    login_body->set_server_id(srsp.server_id());
    login_body->set_login_time_sec(srsp.login_time_sec());
    login_body->set_kicked_previous(srsp.kicked_previous());
    login_body->set_session_id(srsp.session_id());
    login_body->set_generation(srsp.generation());
    if (!brsp.profile_pb().empty())
        login_body->mutable_profile()->ParseFromString(brsp.profile_pb());
    rsp.set_ok(true);
    rsp.set_message("login ok");
}

void AbortReconnectCandidate(uint64_t player_id, const std::string &session_id,
                             const std::string &operation_id,
                             const std::string &candidate_fence_token) {
    sess::AbortReconnectRequest areq;
    areq.set_player_id(player_id);
    areq.set_session_id(session_id);
    areq.set_operation_id(operation_id);
    areq.set_candidate_fence_token(candidate_fence_token);
    sess::AbortReconnectResponse arsp;
    GatewayAuthClients::Instance().AbortReconnect(areq, &arsp);
}

void BuildPrepareReconnectRequest(const std::string &gateway_instance_id, uint64_t connection_id,
                                  const game::ReconnectReq &rec,
                                  sess::PrepareReconnectRequest *preq) {
    preq->set_player_id(rec.player_id());
    preq->set_session_id(rec.session_id());
    preq->set_reconnect_ticket(rec.reconnect_ticket());
    preq->set_gateway_instance_id(gateway_instance_id);
    preq->set_last_server_seq(rec.last_server_seq());
    preq->set_operation_id("rec:" + gateway_instance_id + ":" + std::to_string(connection_id) +
                           ":" + rec.session_id() + ":" + rec.reconnect_ticket());
}

void BuildReconnectBindRequest(const std::string &gateway_instance_id, uint64_t connection_id,
                               uint64_t player_id, const sess::PrepareReconnectResponse &prsp,
                               glrpc::BindPlayerRequest *breq) {
    breq->set_request_id(connection_id);
    breq->set_player_id(player_id);
    breq->set_session_id(prsp.session_id());
    breq->set_fence_token(prsp.candidate_fence_token());
    breq->set_gamelogic_instance_id(prsp.gamelogic_instance_id());
    breq->set_map_instance_id(prsp.map_instance_id());
    breq->set_map_owner_epoch(prsp.map_owner_epoch());
    breq->set_route_version(prsp.route_version());
    breq->set_gateway_instance_id(gateway_instance_id);
    breq->set_generation(prsp.candidate_generation());
    breq->set_idempotency_key(prsp.session_id() + ":rebind");
    breq->set_trace_context(luna::TraceContext::CurrentOrGenerate("reconn"));
}

void CollectReconnectReplay(uint64_t player_id, const std::string &session_id, uint64_t last_seq,
                            std::vector<PushReplayEntry> *replay, bool *need_snap) {
    *need_snap = false;
    replay->clear();
    if (PushReplayStore::Instance().Available()) {
        if (!PushReplayStore::Instance().ReplayAfter(player_id, session_id, last_seq, replay,
                                                     need_snap)) {
            if (!*need_snap)
                *need_snap = true;
        }
    } else {
        if (!PushReplayCache::Instance().ReplayAfter(player_id, last_seq, replay, need_snap) &&
            last_seq != 0) {
            *need_snap = true;
        }
    }
    // 回放过大时改走全量快照，避免重连瞬间把 send_buf 打满（本轮压测 close drops 主因之一）。
    constexpr size_t kMaxReconnectReplay = 8;
    constexpr size_t kMaxReconnectReplayBytes = 48 * 1024;
    if (!*need_snap && replay->size() > kMaxReconnectReplay) {
        *need_snap = true;
        replay->clear();
    } else if (!*need_snap && !replay->empty()) {
        size_t bytes = 0;
        for (const auto &e : *replay)
            bytes += e.payload.size();
        if (bytes > kMaxReconnectReplayBytes) {
            *need_snap = true;
            replay->clear();
        }
    }
}

void EnqueueReconnectReplayPayloads(const std::vector<PushReplayEntry> &replay,
                                    game::ReconnectRsp *body, GatewayLoginRoute *route_out) {
    if (replay.empty()) {
        body->set_replay_from_seq(0);
        return;
    }
    body->set_replay_from_seq(replay.front().server_seq);
    if (!route_out)
        return;
    for (const auto &e : replay) {
        // 重连补发必须是 ServerPushEnvelope，保留原始 server_seq / message_type
        game::GameResponse env;
        env.set_ok(true);
        env.set_message("server_push");
        auto *p = env.mutable_server_push();
        p->set_server_seq(e.server_seq);
        p->set_message_type(e.message_type.empty() ? "replay" : e.message_type);
        p->set_payload(e.payload);
        p->set_reliable(e.reliable);
        p->set_coalescable(false);
        std::string body_bytes;
        if (env.SerializeToString(&body_bytes))
            route_out->pending_push_payloads.push_back(std::move(body_bytes));
    }
}

void ExportAndEnqueueFullSnapshot(uint64_t player_id, const sess::CommitReconnectResponse &crsp,
                                  game::ReconnectRsp *body, GatewayLoginRoute *route_out) {
    glrpc::ExportPlayerSnapshotRequest er;
    er.set_player_id(player_id);
    er.set_session_id(crsp.session_id());
    er.set_fence_token(crsp.fence_token());
    er.set_transfer_id("reconnect-full-snap");
    er.set_target_gamelogic_id(crsp.gamelogic_instance_id());
    glrpc::ExportPlayerSnapshotResponse xrsp;
    const bool export_ok = GatewayAuthClients::Instance().ExportPlayerSnapshot(
                               crsp.gamelogic_instance_id(), er, &xrsp) &&
                           xrsp.ok() && xrsp.has_snapshot();
    if (!export_ok) {
        body->set_need_full_snapshot(true);
        body->set_message("reconnect ok; full_snapshot_export_failed_retry");
        return;
    }
    if (!route_out)
        return;
    game::GameResponse snap_rsp;
    snap_rsp.set_ok(true);
    snap_rsp.set_message("full_snapshot");
    auto *fs = snap_rsp.mutable_full_snapshot();
    bool filled = false;
    // 解析失败时不要另造一份 ok=true、没有 aoi_entities 的壳。客户端会按全量替换，空列表等于把视野里的人删掉。
    if (!xrsp.public_full_snapshot().empty() && fs->ParseFromString(xrsp.public_full_snapshot()) &&
        fs->ok() && fs->player_id() != 0) {
        filled = true;
    }
    if (!filled) {
        body->set_need_full_snapshot(true);
        body->set_message("reconnect ok; full_snapshot_empty_retry");
        return;
    }
    std::string snap_payload;
    uint64_t seq = 0;
    bool stored = true;
    const std::string &sid = crsp.session_id();
    if (PushReplayStore::Instance().Available()) {
        seq = PushReplayStore::Instance().ReserveSeq(player_id, sid);
        if (seq == 0) {
            body->set_need_full_snapshot(true);
            body->set_message("reconnect ok; full_snapshot_reserve_failed_retry");
            stored = false;
        } else {
            fs->set_baseline_server_seq(seq);
            if (!snap_rsp.SerializeToString(&snap_payload)) {
                body->set_need_full_snapshot(true);
                body->set_message("reconnect ok; full_snapshot_encode_failed_retry");
                stored = false;
            } else if (!PushReplayStore::Instance().AppendReserved(player_id, sid, seq,
                                                                   "full_snapshot", snap_payload)) {
                body->set_need_full_snapshot(true);
                body->set_message("reconnect ok; full_snapshot_store_failed_retry");
                stored = false;
            } else if (!PushReplayStore::Instance().CommitSnapshot(player_id, sid, seq)) {
                body->set_need_full_snapshot(true);
                body->set_message("reconnect ok; full_snapshot_commit_failed_retry");
                stored = false;
            }
        }
    } else if (!snap_rsp.SerializeToString(&snap_payload)) {
        body->set_need_full_snapshot(true);
        body->set_message("reconnect ok; full_snapshot_encode_failed_retry");
        stored = false;
    }
    if (!stored)
        return;
    game::GameResponse env;
    env.set_ok(true);
    env.set_message("server_push");
    auto *p = env.mutable_server_push();
    p->set_server_seq(seq);
    p->set_message_type("full_snapshot");
    p->set_payload(snap_payload);
    p->set_reliable(true);
    std::string env_bytes;
    if (env.SerializeToString(&env_bytes))
        route_out->pending_push_payloads.push_back(std::move(env_bytes));
    else
        route_out->pending_push_payloads.push_back(std::move(snap_payload));
}

void ApplyReconnectRouteOut(GatewayLoginRoute *route_out, uint64_t player_id,
                            const sess::CommitReconnectResponse &crsp) {
    if (!route_out)
        return;
    route_out->player_id = player_id;
    route_out->session_id = crsp.session_id();
    route_out->fence_token = crsp.fence_token();
    route_out->generation = crsp.generation();
    route_out->gamelogic_instance_id = crsp.gamelogic_instance_id();
    route_out->map_instance_id = crsp.map_instance_id();
    route_out->map_owner_epoch = crsp.map_owner_epoch();
    route_out->route_version = crsp.route_version();
    route_out->pending_push_payloads.clear();
    route_out->need_full_snapshot = false;
}

void FillReconnectSuccessBody(game::ReconnectRsp *body, const sess::CommitReconnectResponse &crsp,
                              bool on_map) {
    body->set_ok(true);
    body->set_message("reconnect ok");
    body->set_token(crsp.fence_token());
    body->set_session_id(crsp.session_id());
    body->set_generation(crsp.generation());
    body->set_map_instance_id(crsp.map_instance_id());
    body->set_gamelogic_instance_id(crsp.gamelogic_instance_id());
    // BindPlayer.on_map：false 时客户端必须再 EnterMap，不能直接 Move。
    // 注意：map_instance_id==0 且 on_map=true 时不要误标 need_enter_map（会逼客户端再进图撞 softcap）。
    body->set_on_map(on_map);
    body->set_need_enter_map(!on_map);
    if (body->need_enter_map())
        body->set_message("reconnect ok; not_on_map_enter_map_required");
}

bool LogoutUnbindLogic(const GatewayConnRegistry::Bind &bind, uint64_t player_id,
                       const std::string &session_id, const std::string &fence,
                       const std::string &gateway_instance_id, game::GameResponse *rsp) {
    if (bind.gamelogic_instance_id.empty())
        return true;
    if (!GatewayAuthClients::Instance().ready()) {
        rsp->set_ok(false);
        rsp->set_error_code("ERR_DEPENDENCY_UNAVAILABLE");
        rsp->set_message("logic client not ready");
        auto *body = rsp->mutable_logout();
        body->set_ok(false);
        body->set_message("logic client not ready");
        LOG_WARN << "Logout logic unavailable player=" << player_id << " gw=" << gateway_instance_id
                 << " logic=" << bind.gamelogic_instance_id;
        return false;
    }
    glrpc::UnbindPlayerRequest ureq;
    ureq.set_player_id(player_id);
    ureq.set_session_id(session_id);
    ureq.set_fence_token(fence);
    ureq.set_reason("logout");
    ureq.set_idempotency_key(session_id + ":unbind");
    glrpc::UnbindPlayerResponse ursp;
    const bool rpc_ok =
        GatewayAuthClients::Instance().UnbindPlayer(bind.gamelogic_instance_id, ureq, &ursp);
    if (!(rpc_ok && ursp.ok())) {
        rsp->set_ok(false);
        rsp->set_error_code("ERR_INTERNAL");
        rsp->set_message(ursp.message().empty() ? "unbind failed" : ursp.message());
        auto *body = rsp->mutable_logout();
        body->set_ok(false);
        body->set_message(rsp->message());
        LOG_WARN << "Logout unbind failed player=" << player_id
                 << " logic=" << bind.gamelogic_instance_id << " map=" << bind.map_instance_id
                 << " rpc=" << rpc_ok << " msg=" << ursp.message();
        return false;
    }
    return true;
}

bool LogoutSession(uint64_t player_id, const std::string &session_id, const std::string &fence,
                   game::LogoutRsp *body) {
    body->set_ok(false);
    if (GatewayAuthClients::Instance().ready()) {
        sess::LogoutRequest lreq;
        lreq.set_player_id(player_id);
        lreq.set_session_id(session_id);
        lreq.set_fence_token(fence);
        sess::LogoutResponse lrsp;
        const bool rpc_ok = GatewayAuthClients::Instance().LogoutV2(lreq, &lrsp);
        const bool ok = rpc_ok && lrsp.ok();
        body->set_ok(ok);
        body->set_message(lrsp.message().empty() ? (ok ? "logout ok" : "logout failed")
                                                 : lrsp.message());
        return ok;
    }
    if (SessionRpcClient::Instance().ready()) {
        game::LogoutReq legacy;
        legacy.set_player_id(player_id);
        legacy.set_token(fence);
        SessionRpcClient::Instance().Logout(legacy, body);
        return body->ok();
    }
    body->set_message("session client not ready");
    return false;
}

}  // namespace

// 阻塞调用线程。Auth 失败不建 Session。没有 Logic 或 Bind 失败都 RollbackAcquiredSession。
// 同连接再次登录先改到新 session，再通知旧会话。这里只写出路由，RememberBind 由调用方做。
bool OrchestrateGatewayLogin(const std::string &gateway_instance_id, uint64_t connection_id,
                             const std::string &request_payload, std::string *response_frame,
                             GatewayLoginRoute *route_out) {
    if (route_out)
        *route_out = GatewayLoginRoute{};
    game::GameRequest req;
    game::GameResponse rsp;
    if (!req.ParseFromString(request_payload) || !req.has_login()) {
        rsp.set_ok(false);
        rsp.set_message("invalid login payload");
        return EncodeResponse(rsp, response_frame, connection_id);
    }
    rsp.set_seq(req.seq());
    rsp.mutable_login();
    luna::ScopedTrace login_trace("", "login", req.login().player_id());

    {
        std::string maint_msg;
        if (req.login().player_id() != 0 &&
            !MaintenanceGate::Instance().AllowLogin(req.login().player_id(), &maint_msg)) {
            return FailLoginRsp(rsp, maint_msg, gameproto::kErrMaintenance, response_frame,
                                connection_id);
        }
    }

    if (!GatewayAuthClients::Instance().ready()) {
        return FailLoginRsp(rsp, "auth/session client not ready",
                            gameproto::kErrDependencyUnavailable, response_frame, connection_id);
    }

    auth::LoginRequest areq;
    BuildAuthLoginRequest(req.login(), &areq);
    auth::LoginResponse arsp;
    auto auth_budget = LoginAdmission::StagePermit::Try(LoginAdmission::Stage::Auth, false);
    if (!auth_budget) {
        return FailLoginRsp(rsp, "login admission", gameproto::kErrOverloaded, response_frame,
                            connection_id);
    }
    if (!GatewayAuthClients::Instance().AuthLogin(areq, &arsp) || !arsp.ok()) {
        return FailLoginRsp(rsp, arsp.message().empty() ? "auth failed" : arsp.message(),
                            arsp.error_code(), response_frame, connection_id);
    }
    {
        std::string maint_msg;
        if (!MaintenanceGate::Instance().AllowLogin(arsp.player_id(), &maint_msg)) {
            return FailLoginRsp(rsp, maint_msg, gameproto::kErrMaintenance, response_frame,
                                connection_id);
        }
    }

    sess::AcquireSessionRequest sreq;
    BuildAcquireSessionRequest(gateway_instance_id, connection_id, req.login(), arsp, &sreq);
    sess::AcquireSessionResponse srsp;
    auto session_budget = LoginAdmission::StagePermit::Try(LoginAdmission::Stage::Session, false);
    if (!session_budget) {
        return FailLoginRsp(rsp, "login admission", gameproto::kErrOverloaded, response_frame,
                            connection_id);
    }
    if (!GatewayAuthClients::Instance().AcquireSession(sreq, &srsp) || !srsp.ok()) {
        return FailLoginRsp(rsp, srsp.message().empty() ? "acquire session failed" : srsp.message(),
                            srsp.error_code(), response_frame, connection_id);
    }

    if (srsp.gamelogic_instance_id().empty()) {
        RollbackAcquiredSession(arsp.player_id(), srsp, sreq.operation_id(), false);
        return FailLoginRsp(rsp, "no logic assigned", gameproto::kErrDependencyUnavailable,
                            response_frame, connection_id);
    }

    glrpc::BindPlayerRequest breq;
    BuildLoginBindRequest(gateway_instance_id, connection_id, arsp.player_id(), srsp, &breq);
    glrpc::BindPlayerResponse brsp;
    auto bind_budget = LoginAdmission::StagePermit::Try(LoginAdmission::Stage::Bind, false);
    if (!bind_budget) {
        return FailLoginRsp(rsp, "login admission", gameproto::kErrOverloaded, response_frame,
                            connection_id);
    }
    if (!GatewayAuthClients::Instance().BindPlayer(srsp.gamelogic_instance_id(), breq, &brsp) ||
        !brsp.ok()) {
        RollbackAcquiredSession(arsp.player_id(), srsp, sreq.operation_id(), true);
        return FailLoginRsp(rsp, brsp.message().empty() ? "bind player failed" : brsp.message(),
                            brsp.error_code(), response_frame, connection_id);
    }

    if (connection_id != 0) {
        GatewayConnRegistry::Instance().RetargetSession(connection_id, arsp.player_id(),
                                                        srsp.session_id(), srsp.generation(),
                                                        srsp.fence_token());
    }

    NotifyLoginSessionReplaced(arsp.player_id(), srsp);

    if (SessionRpcClient::Instance().ready()) {
        SessionRpcClient::Instance().BindConnection(arsp.player_id(), srsp.fence_token(),
                                                    gateway_instance_id, connection_id);
    }

    ApplyLoginRouteOut(route_out, arsp.player_id(), srsp);
    FillLoginSuccessBody(rsp, srsp, brsp);
    static std::atomic<uint32_t> login_logs{0};
    if ((login_logs.fetch_add(1, std::memory_order_relaxed) & 31) == 0) {
        LOG_INFO << "Gateway login orchestrated player=" << arsp.player_id()
                 << " logic=" << srsp.gamelogic_instance_id() << " conn=" << connection_id;
    }
    return EncodeResponse(rsp, response_frame, connection_id);
}

// 只打 Auth.Register。不 AcquireSession，也不 RememberBind。
bool OrchestrateGatewayRegister(const std::string &request_payload, std::string *response_frame) {
    game::GameRequest req;
    game::GameResponse rsp;
    if (!req.ParseFromString(request_payload) || !req.has_register_()) {
        rsp.set_ok(false);
        rsp.set_message("invalid register payload");
        return EncodeResponse(rsp, response_frame);
    }
    rsp.set_seq(req.seq());
    auto *body = rsp.mutable_register_();
    if (!GatewayAuthClients::Instance().ready()) {
        body->set_ok(false);
        body->set_message("auth client not ready");
        rsp.set_ok(false);
        rsp.set_message(body->message());
        return EncodeResponse(rsp, response_frame);
    }
    auth::RegisterRequest areq;
    areq.set_device_id(req.register_().device_id());
    areq.set_display_name(req.register_().display_name());
    areq.set_password(req.register_().password());
    auth::RegisterResponse arsp;
    if (!GatewayAuthClients::Instance().AuthRegister(areq, &arsp) || !arsp.ok()) {
        body->set_ok(false);
        body->set_message(arsp.message().empty() ? "register failed" : arsp.message());
        rsp.set_ok(false);
        rsp.set_message(body->message());
        rsp.set_error_code(arsp.error_code());
        return EncodeResponse(rsp, response_frame);
    }
    body->set_ok(true);
    body->set_message("ok");
    body->set_player_id(arsp.player_id());
    rsp.set_ok(true);
    rsp.set_message("ok");
    return EncodeResponse(rsp, response_frame);
}

// Prepare 失败直接回错。没有 Logic 或 Bind 失败时丢掉这次候选。Commit 失败先 Unbind。
// 成功写出路由和可靠补发。本地绑定仍由调用方 RememberBind。
bool OrchestrateGatewayReconnect(const std::string &gateway_instance_id, uint64_t connection_id,
                                 const std::string &request_payload, std::string *response_frame,
                                 GatewayLoginRoute *route_out) {
    if (route_out)
        *route_out = GatewayLoginRoute{};
    game::GameRequest req;
    game::GameResponse rsp;
    if (!req.ParseFromString(request_payload) || !req.has_reconnect()) {
        rsp.set_ok(false);
        rsp.set_message("invalid reconnect payload");
        return EncodeResponse(rsp, response_frame);
    }
    rsp.set_seq(req.seq());
    auto *body = rsp.mutable_reconnect();
    luna::ScopedTrace reconn_trace("", "reconn", req.reconnect().player_id());

    {
        std::string maint_msg;
        if (!MaintenanceGate::Instance().AllowReconnect(req.reconnect().player_id(), &maint_msg)) {
            return FailReconnectRsp(rsp, maint_msg, response_frame, gameproto::kErrMaintenance);
        }
    }

    if (!GatewayAuthClients::Instance().ready()) {
        return FailReconnectRsp(rsp, "session client not ready", response_frame);
    }

    sess::PrepareReconnectRequest preq;
    BuildPrepareReconnectRequest(gateway_instance_id, connection_id, req.reconnect(), &preq);
    sess::PrepareReconnectResponse prsp;
    if (!GatewayAuthClients::Instance().PrepareReconnect(preq, &prsp) || !prsp.ok()) {
        return FailReconnectRsp(
            rsp, prsp.message().empty() ? "prepare reconnect failed" : prsp.message(),
            response_frame);
    }
    if (prsp.gamelogic_instance_id().empty()) {
        AbortReconnectCandidate(req.reconnect().player_id(), prsp.session_id(), preq.operation_id(),
                                prsp.candidate_fence_token());
        return FailReconnectRsp(rsp, "reconnect missing logic route", response_frame);
    }

    glrpc::BindPlayerRequest breq;
    BuildReconnectBindRequest(gateway_instance_id, connection_id, req.reconnect().player_id(), prsp,
                              &breq);
    glrpc::BindPlayerResponse brsp;
    auto bind_budget = LoginAdmission::StagePermit::Try(LoginAdmission::Stage::Bind, true);
    if (!bind_budget) {
        return FailReconnectRsp(rsp, "login admission", response_frame, gameproto::kErrOverloaded);
    }
    if (!GatewayAuthClients::Instance().BindPlayer(prsp.gamelogic_instance_id(), breq, &brsp) ||
        !brsp.ok()) {
        AbortReconnectCandidate(req.reconnect().player_id(), prsp.session_id(), preq.operation_id(),
                                prsp.candidate_fence_token());
        return FailReconnectRsp(rsp, brsp.message().empty() ? "rebind failed" : brsp.message(),
                                response_frame);
    }

    sess::CommitReconnectRequest creq;
    creq.set_player_id(req.reconnect().player_id());
    creq.set_session_id(prsp.session_id());
    creq.set_operation_id(preq.operation_id());
    creq.set_candidate_fence_token(prsp.candidate_fence_token());
    creq.set_candidate_generation(prsp.candidate_generation());
    creq.set_gateway_instance_id(gateway_instance_id);
    creq.set_connection_id(connection_id);
    sess::CommitReconnectResponse crsp;
    if (!GatewayAuthClients::Instance().CommitReconnect(creq, &crsp) || !crsp.ok()) {
        glrpc::UnbindPlayerRequest ureq;
        ureq.set_player_id(req.reconnect().player_id());
        ureq.set_session_id(prsp.session_id());
        ureq.set_fence_token(prsp.candidate_fence_token());
        ureq.set_reason("commit_reconnect_failed");
        glrpc::UnbindPlayerResponse ursp;
        GatewayAuthClients::Instance().UnbindPlayer(prsp.gamelogic_instance_id(), ureq, &ursp);
        return FailReconnectRsp(rsp,
                                crsp.message().empty() ? "commit reconnect failed" : crsp.message(),
                                response_frame);
    }

    if (SessionRpcClient::Instance().ready()) {
        SessionRpcClient::Instance().BindConnection(req.reconnect().player_id(), crsp.fence_token(),
                                                    gateway_instance_id, connection_id);
    }

    ApplyReconnectRouteOut(route_out, req.reconnect().player_id(), crsp);
    const bool on_map = brsp.on_map();
    FillReconnectSuccessBody(body, crsp, on_map);

    // 可靠 Push 回放（跨 Gateway Redis）；缺口则 NeedFullSnapshot，禁止伪成功补发
    const uint64_t last_seq = req.reconnect().last_server_seq();
    bool need_snap = false;
    std::vector<PushReplayEntry> replay;
    CollectReconnectReplay(req.reconnect().player_id(), crsp.session_id(), last_seq, &replay,
                           &need_snap);
    body->set_need_full_snapshot(need_snap);
    if (!need_snap && !replay.empty())
        EnqueueReconnectReplayPayloads(replay, body, route_out);
    else
        body->set_replay_from_seq(0);

    // 缺口：真正生成并下发全量状态快照；导出失败不得发送 ok=true 伪快照
    if (need_snap)
        ExportAndEnqueueFullSnapshot(req.reconnect().player_id(), crsp, body, route_out);

    if (route_out) {
        route_out->need_full_snapshot = need_snap;
        route_out->last_server_seq = last_seq;
    }

    rsp.set_ok(true);
    if (need_snap && body->message().find("enter_map") == std::string::npos)
        body->set_message(std::string(body->message()) + "; need_full_snapshot");
    rsp.set_message(body->message());
    LOG_INFO << "Gateway reconnect orchestrated player=" << req.reconnect().player_id()
             << " logic=" << crsp.gamelogic_instance_id() << " conn=" << connection_id
             << " need_snap=" << need_snap << " on_map=" << on_map
             << " need_enter_map=" << body->need_enter_map() << " replay_n=" << replay.size();
    return EncodeResponse(rsp, response_frame);
}

// 身份以连接表为准。先 Unbind Logic，再 Session Logout。
// 编码成功不等于 Session 已离线；clear_bind 只在 LogoutAuthoritativeOk 时为真。
bool OrchestrateGatewayLogout(const std::string &gateway_instance_id, uint64_t connection_id,
                              const std::string &request_payload, std::string *response_frame,
                              GatewayLogoutResult *result) {
    (void)gateway_instance_id;
    GatewayLogoutResult local;
    GatewayLogoutResult *out = result ? result : &local;
    *out = GatewayLogoutResult{};

    auto finish = [&](game::GameResponse &rsp) -> bool {
        out->encoded = EncodeResponse(rsp, response_frame);
        out->clear_bind = LogoutAuthoritativeOk(*out);
        return out->encoded;
    };

    game::GameRequest req;
    game::GameResponse rsp;
    if (!req.ParseFromString(request_payload) || !req.has_logout()) {
        rsp.set_ok(false);
        rsp.set_error_code("ERR_INVALID_ARGUMENT");
        rsp.set_message("invalid logout");
        auto *body = rsp.mutable_logout();
        body->set_ok(false);
        body->set_message("invalid logout");
        return finish(rsp);
    }
    rsp.set_seq(req.seq());

    GatewayConnRegistry::Bind bind;
    const bool has_bind = GatewayConnRegistry::Instance().FindByConnection(connection_id, &bind);
    if (!has_bind) {
        // 未绑定：可能是重复 Logout。调用方用连接级标记判定幂等。
        rsp.set_ok(false);
        rsp.set_error_code("ERR_UNAUTHENTICATED");
        rsp.set_message("not bound");
        auto *body = rsp.mutable_logout();
        body->set_ok(false);
        body->set_message("not bound");
        return finish(rsp);
    }

    // 已绑定连接：完全忽略客户端自报 player/session/fence。
    const uint64_t player_id = bind.player_id;
    const std::string session_id = bind.session_id;
    const std::string fence = bind.token;

    out->logic_ok = true;
    if (!LogoutUnbindLogic(bind, player_id, session_id, fence, gateway_instance_id, &rsp)) {
        out->logic_ok = false;
        return finish(rsp);
    }

    game::LogoutRsp body;
    out->session_ok = LogoutSession(player_id, session_id, fence, &body);
    rsp.mutable_logout()->CopyFrom(body);
    if (!out->session_ok) {
        rsp.set_ok(false);
        rsp.set_error_code("ERR_DEPENDENCY_UNAVAILABLE");
        rsp.set_message(body.message().empty() ? "session logout failed" : body.message());
        LOG_WARN << "Logout session failed player=" << player_id
                 << " logic=" << bind.gamelogic_instance_id << " map=" << bind.map_instance_id
                 << " msg=" << body.message();
        return finish(rsp);
    }

    rsp.set_ok(true);
    rsp.set_error_code("OK");
    rsp.set_message(body.message());
    LOG_INFO << "Gateway logout orchestrated player=" << player_id
             << " logic=" << bind.gamelogic_instance_id << " map=" << bind.map_instance_id
             << " conn=" << connection_id;
    return finish(rsp);
}

namespace {

// 先占住这个玩家的串行队列名额，避免 Logout 和这次登录叠在一起。RPC 在 RpcOffloadPool。
// 投递失败就清掉 in-flight。回包不进这条队列。
template <typename Fn> bool LaunchRpcOffload(uint64_t shard_key, Fn fn) {
    PlayerSerialQueue::Instance().MarkAsyncInFlight(shard_key);
    auto heap = std::make_shared<Fn>(std::move(fn));
    if (!RpcOffloadPool::Instance().TryPostFast([heap]() { (*heap)(); })) {
        PlayerSerialQueue::Instance().ClearAsyncInFlight(shard_key);
        return false;
    }
    return true;
}

}  // namespace

// 受理成功只表示已经丢进 offload。done 在 offload 线程调用，由调用方把帧写回连接。
bool BeginOrchestrateGatewayLogin(const std::string &gateway_instance_id, uint64_t connection_id,
                                  const std::string &request_payload, uint64_t shard_key,
                                  GatewayAuthDone done) {
    if (!done)
        return false;
    return LaunchRpcOffload(shard_key, [gateway_instance_id, connection_id, request_payload,
                                        shard_key, done = std::move(done)]() mutable {
        std::string out;
        GatewayLoginRoute route;
        std::string device_id;
        game::GameRequest wave_req;
        if (wave_req.ParseFromString(request_payload) && wave_req.has_login())
            device_id = wave_req.login().device_id();
        NoteLoadTestBotLogin(device_id, BotLoginWaveEvent::Start);
        const auto rpc_t0 = std::chrono::steady_clock::now();
        const bool ok = OrchestrateGatewayLogin(gateway_instance_id, connection_id, request_payload,
                                                &out, &route);
        NoteLoadTestBotLogin(device_id,
                             ok ? BotLoginWaveEvent::FinishOk : BotLoginWaveEvent::FinishFail);
        NotePktStage("login", "rpc",
                     std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - rpc_t0)
                         .count(),
                     connection_id, 0, 0, 0, 0);
        // 回包直接写回这条连接。完成回调再进玩家队列时，600 人重连会拖过客户端时限。
        done(ok, std::move(out), std::move(route));
        PlayerSerialQueue::Instance().ClearAsyncInFlight(shard_key);
    });
}

// 不占 Login/Reconnect 的 flow 槽。offload 上跑注册，done 在同一线程调用。
bool BeginOrchestrateGatewayRegister(const std::string &request_payload, uint64_t shard_key,
                                     GatewayAuthDone done) {
    if (!done)
        return false;
    return LaunchRpcOffload(shard_key,
                            [request_payload, shard_key, done = std::move(done)]() mutable {
                                std::string out;
                                const auto rpc_t0 = std::chrono::steady_clock::now();
                                const bool ok = OrchestrateGatewayRegister(request_payload, &out);
                                NotePktStage("register", "rpc",
                                             std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 std::chrono::steady_clock::now() - rpc_t0)
                                                 .count(),
                                             0, 0, 0, 0, 0);
                                done(ok, std::move(out), GatewayLoginRoute{});
                                PlayerSerialQueue::Instance().ClearAsyncInFlight(shard_key);
                            });
}

// 与登录相同：offload 上跑同步重连，done 直接回调，不进玩家队列。
bool BeginOrchestrateGatewayReconnect(const std::string &gateway_instance_id,
                                      uint64_t connection_id, const std::string &request_payload,
                                      uint64_t shard_key, GatewayAuthDone done) {
    if (!done)
        return false;
    return LaunchRpcOffload(shard_key, [gateway_instance_id, connection_id, request_payload,
                                        shard_key, done = std::move(done)]() mutable {
        std::string out;
        GatewayLoginRoute route;
        const auto rpc_t0 = std::chrono::steady_clock::now();
        const bool ok = OrchestrateGatewayReconnect(gateway_instance_id, connection_id,
                                                    request_payload, &out, &route);
        NotePktStage("reconnect", "rpc",
                     std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - rpc_t0)
                         .count(),
                     connection_id, 0, 0, 0, 0);
        done(ok, std::move(out), std::move(route));
        PlayerSerialQueue::Instance().ClearAsyncInFlight(shard_key);
    });
}

}  // namespace gameproto
