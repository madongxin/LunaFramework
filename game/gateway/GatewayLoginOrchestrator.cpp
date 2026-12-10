/**
 * @file GatewayLoginOrchestrator.cpp
 * @brief Gateway 侧登录（Login）、注册（Register）、重连（Reconnect）、登出（Logout）的完整编排实现。
 *
 * 架构与并发模型：
 * - 所有 OrchestrateGateway* 为同步阻塞函数，会依次调用 AuthService / SessionService / GameLogicService
 *   的 bRPC 接口；生产路径不得在 EventLoop 线程直接调用。
 * - 对应的 BeginOrchestrateGateway* 先通过 PlayerSerialQueue::MarkAsyncInFlight 占住玩家串行槽位，
 *   再卸载到 RpcOffloadPool 执行同步编排；完成后在 offload 线程直接回调 done 写回连接，不回玩家队列。
 * - 三类补偿的语义区分（严禁混用）：
 *   1) RollbackAcquiredSession：登录半成品回滚——有被顶掉的旧会话则恢复旧会话，否则走 CompensateLogout；
 *   2) CompensateLogout：真登出，直接销毁 Redis 中刚创建的半成品会话（不留宽限期）；
 *   3) CompensateGatewaySession：Bind 已成功但连接/flow 已失效——只发 MarkDisconnected，保留重连宽限期。
 */
#include "GatewayLoginOrchestrator.h"
#include "GatewayLogoutPolicy.h"

#include "GatewayAuthClient.h"
#include "GatewayLogicClient.h"
#include "GatewaySessionClient.h"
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

/**
 * @brief 统一提升公共错误码并将 GameResponse 序列化为带长度前缀的 TCP 协议帧。
 *
 * PromotePublicError 会补齐外层 error_code/ok 语义并统计错误码指标，确保客户端收到一致的错误格式。
 */
static bool EncodeResponse(game::GameResponse &rsp, std::string *frame, uint64_t conn_id = 0) {
    gameproto::PromotePublicError(&rsp, conn_id);
    std::string body;
    if (!rsp.SerializeToString(&body))
        return false;
    return EncodeFrame(body, frame);
}

/**
 * @brief 登录半成品销毁补偿：当 AcquireSession 成功但后续 Bind 失败且无旧会话可恢复时调用。
 *
 * 直接调用 Session Logout 销毁刚创建的会话（不留宽限期），避免 Redis 残留无主 ONLINE 会话；
 * 优先走新接口 LogoutV2，不可用时回落到旧的 SessionRpcClient::Logout。
 */
static void CompensateLogout(uint64_t player_id, const std::string &session_id,
                             const std::string &fence) {
    sess::LogoutRequest req;
    req.set_player_id(player_id);
    req.set_session_id(session_id);
    req.set_fence_token(fence);
    sess::LogoutResponse rsp;
    if (GatewaySessionClient::Instance().LogoutV2(req, &rsp)) {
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

/**
 * @brief 迟到回调的断线补偿：Bind 已成功，但回调返回时客户端连接已断或 auth flow 已换代。
 *
 * 只调用 MarkDisconnected 进入断线宽限期（允许客户端立刻重连），严禁走 Logout 销毁会话。
 */
void CompensateGatewaySession(uint64_t player_id, const std::string &session_id,
                              const std::string &fence_token, uint64_t generation) {
    sess::MarkDisconnectedRequest req;
    req.set_player_id(player_id);
    req.set_session_id(session_id);
    req.set_fence_token(fence_token);
    req.set_generation(generation);
    sess::MarkDisconnectedResponse rsp;
    if (GatewaySessionClient::Instance().MarkDisconnectedV2(req, &rsp)) {
        LOG_WARN << "Compensate MarkDisconnected player=" << player_id << " ok=" << rsp.ok();
        return;
    }
    if (SessionRpcClient::Instance().ready()) {
        SessionRpcClient::Instance().MarkDisconnected(player_id, fence_token, generation);
        LOG_WARN << "Compensate MarkDisconnected rpc player=" << player_id;
    }
}

namespace {

// ===========================================================================
// Login / Reconnect / Logout 步骤辅助函数
// ===========================================================================

/** 构造统一的登录失败响应并编码为协议帧（同时填写外层 GameResponse 与内层 LoginRsp）。 */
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

/** 构造统一的重连失败响应并编码为协议帧（error_code 非空时一并写入外层错误码）。 */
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

/** 从 AcquireSessionResponse 拷贝被顶掉的上一份会话快照，用于 Bind 失败时向 Session 发起 CAS 恢复。 */
void FillRestorePreviousRequest(uint64_t player_id, const sess::AcquireSessionResponse &srsp,
                                const std::string &operation_id,
                                sess::RestorePreviousSessionRequest *rreq) {
    rreq->set_player_id(player_id);
    // 必须携带本次新建的 current_fence_token，Session 端 Lua CAS 仅在当前仍是该 fence 时才允许回滚。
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

/**
 * @brief AcquireSession 成功后但未能完成 GameLogic.BindPlayer 时的会话回滚。
 *
 * - 若本次 Acquire 顶掉了在线旧会话（previous_session_id 非空），尝试原样恢复旧会话；
 * - 否则说明是全新登录，直接走 CompensateLogout 销毁刚建的会话。
 */
void RollbackAcquiredSession(uint64_t player_id, const sess::AcquireSessionResponse &srsp,
                             const std::string &operation_id, bool log_bind_fail) {
    if (!srsp.previous_session_id().empty()) {
        sess::RestorePreviousSessionRequest rreq;
        FillRestorePreviousRequest(player_id, srsp, operation_id, &rreq);
        sess::RestorePreviousSessionResponse rrsp;
        GatewaySessionClient::Instance().RestorePreviousSession(rreq, &rrsp);
        if (log_bind_fail) {
            LOG_WARN << "Bind failed, restore previous player=" << player_id << " ok=" << rrsp.ok();
        }
    } else {
        CompensateLogout(player_id, srsp.session_id(), srsp.fence_token());
    }
}

/** 将客户端 LoginReq 映射为发往 AuthService.Login 的内部请求（密码/凭证仅传到 Auth，绝不进 Logic）。 */
void BuildAuthLoginRequest(const game::LoginReq &login, auth::LoginRequest *areq) {
    areq->set_player_id(login.player_id());
    areq->set_device_id(login.device_id());
    areq->set_server_id(login.server_id());
    areq->set_credential(login.credential());
}

/** 构造发往 SessionService.AcquireSession 的请求（使用 Auth 返回的权威 account_id / player_id）。 */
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

/** 构造发往 GameLogic.BindPlayer 的登录绑定请求（携带会话栅栏、路由信息及链路追踪上下文）。 */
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

/** 若 AcquireSession 顶掉了旧设备会话，通知 SessionService 异步向旧 Gateway 发起踢连接。 */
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
    GatewaySessionClient::Instance().NotifySessionReplaced(nreq, &nrsp);
}

/** 将 AcquireSession 返回的权威会话与路由快照写入 route_out，供调用方 RememberBind 使用。 */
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

/** 填充登录成功的 LoginRsp（含会话凭据、顶号标记以及 GameLogic 返回的角色基础档案）。 */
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

/** 重连两阶段提交中止：当 PrepareReconnect 之后缺失 Logic 或 BindPlayer 失败时，清理候选凭据。 */
void AbortReconnectCandidate(uint64_t player_id, const std::string &session_id,
                             const std::string &operation_id,
                             const std::string &candidate_fence_token) {
    sess::AbortReconnectRequest areq;
    areq.set_player_id(player_id);
    areq.set_session_id(session_id);
    areq.set_operation_id(operation_id);
    areq.set_candidate_fence_token(candidate_fence_token);
    sess::AbortReconnectResponse arsp;
    GatewaySessionClient::Instance().AbortReconnect(areq, &arsp);
}

/** 构造重连一阶段 PrepareReconnect 请求，并生成按连接与 ticket 绑定的幂等 operation_id。 */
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

/** 构造重连阶段发往 GameLogic.BindPlayer 的重绑请求（使用 Prepare 返回的候选 fence 与 generation）。 */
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

/**
 * @brief 拉取断线期间缺失的可靠 Push 回放列表，或判定需要降级为全量状态快照。
 *
 * 优先读跨 Gateway 共享的 Redis PushReplayStore；不可用时回落本机 PushReplayCache。
 * 若回放窗口已有缺口、或回放条数/总字节超过阈值，则置 *need_snap=true 并清空增量回放，
 * 避免重连瞬间突发大流量撑爆 TCP send_buf。
 */
void CollectReconnectReplay(uint64_t player_id, const std::string &session_id, uint64_t last_seq,
                            std::vector<PushReplayEntry> *replay, bool *need_snap) {
    *need_snap = false;
    replay->clear();
    if (PushReplayStore::Instance().Available()) {
        if (!PushReplayStore::Instance().ReplayAfter(player_id, session_id, last_seq, replay,
                                                     need_snap)) {
            // Redis 读取失败或窗口失配时保守降级为全量快照，禁止伪装成无缺失。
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

/**
 * @brief 将待补发的可靠推送包装为 ServerPushEnvelope 并写入 route_out->pending_push_payloads。
 *
 * 这些载荷会在 FinishGatewayAuth 先发送 ReconnectRsp 之后，再按序通过 SendBySession 刷给客户端。
 */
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

/**
 * @brief 增量回放存在缺口时，向 GameLogic 导出权威全量快照并作为可靠推送排入待发队列。
 *
 * 关键保证：
 * - 若导出失败、反序列化失败或快照不完整，绝不构造空的 ok=true 伪快照（否则会清空客户端视野），
 *   而是保留 need_full_snapshot=true 并在 message 中提示客户端重试拉取。
 * - 若 PushReplayStore 可用，先 ReserveSeq → 写入 baseline_server_seq → AppendReserved → CommitSnapshot，
 *   使后续可靠推送与快照基线严格连续。
 */
void ExportAndEnqueueFullSnapshot(uint64_t player_id, const sess::CommitReconnectResponse &crsp,
                                  game::ReconnectRsp *body, GatewayLoginRoute *route_out) {
    // 1. 向权威 GameLogic 导出玩家当前全量状态快照
    glrpc::ExportPlayerSnapshotRequest er;
    er.set_player_id(player_id);
    er.set_session_id(crsp.session_id());
    er.set_fence_token(crsp.fence_token());
    er.set_transfer_id("reconnect-full-snap");
    er.set_target_gamelogic_id(crsp.gamelogic_instance_id());
    glrpc::ExportPlayerSnapshotResponse xrsp;
    const bool export_ok = GatewayLogicClient::Instance().ExportPlayerSnapshot(
                               crsp.gamelogic_instance_id(), er, &xrsp) &&
                           xrsp.ok() && xrsp.has_snapshot();
    if (!export_ok) {
        body->set_need_full_snapshot(true);
        body->set_message("reconnect ok; full_snapshot_export_failed_retry");
        return;
    }
    if (!route_out)
        return;

    // 2. 校验并还原公网可下发的 FullStateSnapshotRsp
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

    // 3. 写入 Redis 回放存储并推进快照基线序号，确保客户端 ACK 与后续增量推送衔接一致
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

    // 4. 封装为可靠 ServerPushEnvelope，挂入 pending_push_payloads 等待 ReconnectRsp 发出后下发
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

/** 将 CommitReconnect 返回的权威会话与路由写入 route_out，并清空待补发队列初始态。 */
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

/** 填充重连成功的 ReconnectRsp，并根据 GameLogic.BindPlayer 返回的 on_map 指示是否需重新进图。 */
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

/**
 * @brief 登出第一步：向玩家当前绑定的 GameLogic 发起 UnbindPlayer（reason="logout"）。
 *
 * Logic 端会串行清理绑定表、广播 AOI LEAVE、释放地图占位并落库安全点与背包；
 * 若尚未绑定任何 GameLogic 则直接视为成功，进入后续 Session 登出。
 */
bool LogoutUnbindLogic(const GatewayConnRegistry::Bind &bind, uint64_t player_id,
                       const std::string &session_id, const std::string &fence,
                       const std::string &gateway_instance_id, game::GameResponse *rsp) {
    if (bind.gamelogic_instance_id.empty())
        return true;
    if (!GatewaySessionClient::Instance().ready()) {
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
        GatewayLogicClient::Instance().UnbindPlayer(bind.gamelogic_instance_id, ureq, &ursp);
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

/**
 * @brief 登出第二步：调用 SessionService 销毁 Redis 中的权威会话（非宽限断线）。
 *
 * 优先走 LogoutV2；若 GatewayAuthClients 未就绪则回落到旧版 SessionRpcClient::Logout。
 */
bool LogoutSession(uint64_t player_id, const std::string &session_id, const std::string &fence,
                   game::LogoutRsp *body) {
    body->set_ok(false);
    if (GatewaySessionClient::Instance().ready()) {
        sess::LogoutRequest lreq;
        lreq.set_player_id(player_id);
        lreq.set_session_id(session_id);
        lreq.set_fence_token(fence);
        sess::LogoutResponse lrsp;
        const bool rpc_ok = GatewaySessionClient::Instance().LogoutV2(lreq, &lrsp);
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

/**
 * @brief Gateway 侧同步登录编排主流程。
 *
 * 完整链路：
 *   1. 解包 LoginReq 并校验维护门禁（MaintenanceGate）与下游客户端就绪态；
 *   2. AuthService.Login：校验账号/密码并签发 token（Auth 不创建 Session）；
 *   3. SessionService.AcquireSession：经 Redis Lua CAS 创建/顶号会话并分配目标 GameLogic；
 *   4. GameLogic.BindPlayer：在目标逻辑节点绑定会话、加载角色/资产并尝试恢复地图状态；
 *   5. 收尾：同连接重登切换绑定、异步通知顶掉旧设备、向 Session 上报连接映射；
 *   6. 填回路由信息与 LoginRsp，编码为完整 TCP 响应帧。
 *
 * 线程与职责边界：
 * - 本函数会同步阻塞调用线程，生产路径由 BeginOrchestrateGatewayLogin 卸载到 RpcOffloadPool 执行。
 * - Auth 失败不会创建 Session；AcquireSession 之后若未分配 Logic 或 BindPlayer 失败，
 *   由 RollbackAcquiredSession 恢复被顶掉的旧会话（或 CompensateLogout 销毁新建会话）。
 * - 本函数只通过 route_out 输出登录路由，不直接写 Gateway 本地绑定表；
 *   RememberBind 与“连接在途断开时的 MarkDisconnected 补偿”由调用方 FinishGatewayAuth 完成。
 *
 * @param gateway_instance_id 当前 Gateway 实例 ID（用于幂等键、Session 归属与 Push 定向路由）
 * @param connection_id       客户端 TCP 连接 ID
 * @param request_payload     已解帧的 GameRequest protobuf 字节串
 * @param response_frame      [out] 输出编码后的完整响应帧（含长度前缀）
 * @param route_out           [out] 可空；登录成功时写入玩家路由与会话凭据，供调用方 RememberBind
 * @return true 表示响应帧编码成功（业务成功与否以响应内 ok 字段和 route_out 为准）；false 表示编码失败
 */
bool OrchestrateGatewayLogin(const std::string &gateway_instance_id, uint64_t connection_id,
                             const std::string &request_payload, std::string *response_frame,
                             GatewayLoginRoute *route_out) {
    // 每次调用先清空输出路由，避免失败路径残留脏路由被调用方误绑定。
    if (route_out)
        *route_out = GatewayLoginRoute{};

    // ---------- 1. 解包请求与初始化链路追踪 ----------
    game::GameRequest req;
    game::GameResponse rsp;
    if (!req.ParseFromString(request_payload) || !req.has_login()) {
        rsp.set_ok(false);
        rsp.set_message("invalid login payload");
        return EncodeResponse(rsp, response_frame, connection_id);
    }
    // 透传客户端请求 seq，并预先构造 login 响应体，保证所有失败分支都有对称的 LoginRsp。
    rsp.set_seq(req.seq());
    rsp.mutable_login();
    luna::ScopedTrace login_trace("", "login", req.login().player_id());

    // ---------- 2. 维护模式前置门禁与下游可用性检查 ----------
    // 若客户端携带了非 0 player_id，在打 Auth RPC 之前先拦截非白名单玩家，减轻维护期下游压力。
    {
        std::string maint_msg;
        if (req.login().player_id() != 0 &&
            !MaintenanceGate::Instance().AllowLogin(req.login().player_id(), &maint_msg)) {
            return FailLoginRsp(rsp, maint_msg, gameproto::kErrMaintenance, response_frame,
                                connection_id);
        }
    }

    // Auth / Session / Logic 的 bRPC Channel 必须已就绪，否则直接返回依赖不可用。
    if (!GatewaySessionClient::Instance().ready()) {
        return FailLoginRsp(rsp, "auth/session client not ready",
                            gameproto::kErrDependencyUnavailable, response_frame, connection_id);
    }

    // ---------- 3. 阶段一：AuthService.Login（身份认证） ----------
    // 仅负责账号查找、封禁检查与密码校验，不创建 Session。
    auth::LoginRequest areq;
    BuildAuthLoginRequest(req.login(), &areq);
    auth::LoginResponse arsp;
    // 申请 Auth 阶段并发配额（RAII 句柄，离开作用域自动归还），防止密码验证洪泛拖垮后端。
    auto auth_budget = LoginAdmission::StagePermit::Try(LoginAdmission::Stage::Auth, false);
    if (!auth_budget) {
        return FailLoginRsp(rsp, "login admission", gameproto::kErrOverloaded, response_frame,
                            connection_id);
    }
    if (!GatewayAuthClient::Instance().Login(areq, &arsp) || !arsp.ok()) {
        return FailLoginRsp(rsp, arsp.message().empty() ? "auth failed" : arsp.message(),
                            arsp.error_code(), response_frame, connection_id);
    }
    // 认证通过后以 Auth 返回的权威 player_id 复核维护门禁（覆盖客户端未填或伪造 player_id 的情况）。
    {
        std::string maint_msg;
        if (!MaintenanceGate::Instance().AllowLogin(arsp.player_id(), &maint_msg)) {
            return FailLoginRsp(rsp, maint_msg, gameproto::kErrMaintenance, response_frame,
                                connection_id);
        }
    }

    // ---------- 4. 阶段二：SessionService.AcquireSession（建会话/顶号/分配 Logic） ----------
    // operation_id 按 gateway + conn + player + device 稳定生成，确保超时重试具备 Redis 幂等性。
    sess::AcquireSessionRequest sreq;
    BuildAcquireSessionRequest(gateway_instance_id, connection_id, req.login(), arsp, &sreq);
    sess::AcquireSessionResponse srsp;
    auto session_budget = LoginAdmission::StagePermit::Try(LoginAdmission::Stage::Session, false);
    if (!session_budget) {
        return FailLoginRsp(rsp, "login admission", gameproto::kErrOverloaded, response_frame,
                            connection_id);
    }
    if (!GatewaySessionClient::Instance().AcquireSession(sreq, &srsp) || !srsp.ok()) {
        return FailLoginRsp(rsp, srsp.message().empty() ? "acquire session failed" : srsp.message(),
                            srsp.error_code(), response_frame, connection_id);
    }

    // 无可用 GameLogic 实例时必须回滚刚创建的 Session，避免留下无主 ONLINE 幽灵会话。
    if (srsp.gamelogic_instance_id().empty()) {
        RollbackAcquiredSession(arsp.player_id(), srsp, sreq.operation_id(), false);
        return FailLoginRsp(rsp, "no logic assigned", gameproto::kErrDependencyUnavailable,
                            response_frame, connection_id);
    }

    // ---------- 5. 阶段三：GameLogic.BindPlayer（绑定逻辑节点并加载角色态） ----------
    // 携带 fence_token、generation 与路由信息，由目标 GameLogic 串行加载角色并校验幂等键。
    glrpc::BindPlayerRequest breq;
    BuildLoginBindRequest(gateway_instance_id, connection_id, arsp.player_id(), srsp, &breq);
    glrpc::BindPlayerResponse brsp;
    auto bind_budget = LoginAdmission::StagePermit::Try(LoginAdmission::Stage::Bind, false);
    if (!bind_budget) {
        return FailLoginRsp(rsp, "login admission", gameproto::kErrOverloaded, response_frame,
                            connection_id);
    }
    if (!GatewayLogicClient::Instance().BindPlayer(srsp.gamelogic_instance_id(), breq, &brsp) ||
        !brsp.ok()) {
        // Bind 失败：有被顶掉的旧会话则尝试恢复，否则直接登出销毁本次半成品会话。
        RollbackAcquiredSession(arsp.player_id(), srsp, sreq.operation_id(), true);
        return FailLoginRsp(rsp, brsp.message().empty() ? "bind player failed" : brsp.message(),
                            brsp.error_code(), response_frame, connection_id);
    }

    // ---------- 6. 顶号处理与连接映射上报 ----------
    // 同连接重复登录时，先将本连接切换指向新 session/generation/fence，
    // 再触发下面的 NotifyLoginSessionReplaced，防止把当前正在复用的连接当成旧会话踢掉。
    if (connection_id != 0) {
        GatewayConnRegistry::Instance().RetargetSession(connection_id, arsp.player_id(),
                                                        srsp.session_id(), srsp.generation(),
                                                        srsp.fence_token());
    }

    // 若本次登录顶掉了旧设备会话，通知 Session 异步向旧 Gateway 发送 KickConnection。
    NotifyLoginSessionReplaced(arsp.player_id(), srsp);

    // 将 (gateway_instance_id, connection_id) 写回 Session，供推送与异常巡检定位连接。
    if (SessionRpcClient::Instance().ready()) {
        SessionRpcClient::Instance().BindConnection(arsp.player_id(), srsp.fence_token(),
                                                    gateway_instance_id, connection_id);
    }

    // ---------- 7. 组装输出路由与成功响应 ----------
    // route_out 交给上层 FinishGatewayAuth 执行 RememberBind（若此时连接已断则走断线补偿）。
    ApplyLoginRouteOut(route_out, arsp.player_id(), srsp);
    FillLoginSuccessBody(rsp, srsp, brsp);
    // 高并发登录潮下按 1/32 抽样打日志，避免磁盘 I/O 成为瓶颈。
    static std::atomic<uint32_t> login_logs{0};
    if ((login_logs.fetch_add(1, std::memory_order_relaxed) & 31) == 0) {
        LOG_INFO << "Gateway login orchestrated player=" << arsp.player_id()
                 << " logic=" << srsp.gamelogic_instance_id() << " conn=" << connection_id;
    }
    return EncodeResponse(rsp, response_frame, connection_id);
}

/**
 * @brief Gateway 侧同步账号注册编排。
 *
 * 仅转发到 AuthService.Register（由 Auth → GameDB 落库）；
 * 注册成功后不会自动 AcquireSession，也不会绑定当前 TCP 连接，客户端需随后发起 Login。
 */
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
    if (!GatewayAuthClient::Instance().ready()) {
        body->set_ok(false);
        body->set_message("auth client not ready");
        rsp.set_ok(false);
        rsp.set_message(body->message());
        return EncodeResponse(rsp, response_frame);
    }

    // 透传设备 ID、昵称与密码到 AuthService；密码不会经过或留在 GameLogic。
    auth::RegisterRequest areq;
    areq.set_device_id(req.register_().device_id());
    areq.set_display_name(req.register_().display_name());
    areq.set_password(req.register_().password());
    auth::RegisterResponse arsp;
    if (!GatewayAuthClient::Instance().Register(areq, &arsp) || !arsp.ok()) {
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

/**
 * @brief Gateway 侧同步断线重连编排（两阶段重连事务 + 可靠推送补发/全量快照）。
 *
 * 完整链路：
 *   1. 解包 ReconnectReq 并校验维护门禁（AllowReconnect）与下游就绪态；
 *   2. SessionService.PrepareReconnect：在宽限期内校验 ticket 并生成候选 fence/generation；
 *   3. GameLogic.BindPlayer：用候选凭据在原 Logic 节点重绑玩家并确认是否仍在地图上（on_map）；
 *      - 缺失 Logic 或 Bind 失败时调用 AbortReconnectCandidate 丢弃候选；
 *   4. SessionService.CommitReconnect：原子提交新 fence/generation 与新 Gateway 归属；
 *      - Commit 失败时向 Logic 发 UnbindPlayer(commit_reconnect_failed) 撤销步骤 3 的绑定；
 *   5. Session.BindConnection 上报新连接映射，写入 route_out；
 *   6. 根据客户端 last_server_seq 收集增量可靠 Push 回放，若有缺口或超限则导出并排入全量快照。
 *
 * 注：本函数只写出 route_out（含 pending_push_payloads），真正的 RememberBind 与刷出补发由
 *     调用方 FinishGatewayAuth 执行。
 */
bool OrchestrateGatewayReconnect(const std::string &gateway_instance_id, uint64_t connection_id,
                                 const std::string &request_payload, std::string *response_frame,
                                 GatewayLoginRoute *route_out) {
    if (route_out)
        *route_out = GatewayLoginRoute{};

    // ---------- 1. 解包请求、链路追踪与维护门禁 ----------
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

    if (!GatewaySessionClient::Instance().ready()) {
        return FailReconnectRsp(rsp, "session client not ready", response_frame);
    }

    // ---------- 2. 一阶段 PrepareReconnect：校验宽限/ticket 并申请候选凭据 ----------
    sess::PrepareReconnectRequest preq;
    BuildPrepareReconnectRequest(gateway_instance_id, connection_id, req.reconnect(), &preq);
    sess::PrepareReconnectResponse prsp;
    if (!GatewaySessionClient::Instance().PrepareReconnect(preq, &prsp) || !prsp.ok()) {
        return FailReconnectRsp(
            rsp, prsp.message().empty() ? "prepare reconnect failed" : prsp.message(),
            response_frame);
    }
    if (prsp.gamelogic_instance_id().empty()) {
        AbortReconnectCandidate(req.reconnect().player_id(), prsp.session_id(), preq.operation_id(),
                                prsp.candidate_fence_token());
        return FailReconnectRsp(rsp, "reconnect missing logic route", response_frame);
    }

    // ---------- 3. 重绑目标 GameLogic（使用候选 fence/generation） ----------
    glrpc::BindPlayerRequest breq;
    BuildReconnectBindRequest(gateway_instance_id, connection_id, req.reconnect().player_id(), prsp,
                              &breq);
    glrpc::BindPlayerResponse brsp;
    // is_reconnect=true：重连享有更高的准入优先级/配额保护，避免被新登录洪泛饿死。
    auto bind_budget = LoginAdmission::StagePermit::Try(LoginAdmission::Stage::Bind, true);
    if (!bind_budget) {
        return FailReconnectRsp(rsp, "login admission", response_frame, gameproto::kErrOverloaded);
    }
    if (!GatewayLogicClient::Instance().BindPlayer(prsp.gamelogic_instance_id(), breq, &brsp) ||
        !brsp.ok()) {
        AbortReconnectCandidate(req.reconnect().player_id(), prsp.session_id(), preq.operation_id(),
                                prsp.candidate_fence_token());
        return FailReconnectRsp(rsp, brsp.message().empty() ? "rebind failed" : brsp.message(),
                                response_frame);
    }

    // ---------- 4. 二阶段 CommitReconnect：正式生效新凭据与新连接归属 ----------
    sess::CommitReconnectRequest creq;
    creq.set_player_id(req.reconnect().player_id());
    creq.set_session_id(prsp.session_id());
    creq.set_operation_id(preq.operation_id());
    creq.set_candidate_fence_token(prsp.candidate_fence_token());
    creq.set_candidate_generation(prsp.candidate_generation());
    creq.set_gateway_instance_id(gateway_instance_id);
    creq.set_connection_id(connection_id);
    sess::CommitReconnectResponse crsp;
    if (!GatewaySessionClient::Instance().CommitReconnect(creq, &crsp) || !crsp.ok()) {
        // Commit 失败必须向 Logic 撤销刚才用候选凭据完成的 Bind，避免 Logic 侧滞留无效绑定。
        glrpc::UnbindPlayerRequest ureq;
        ureq.set_player_id(req.reconnect().player_id());
        ureq.set_session_id(prsp.session_id());
        ureq.set_fence_token(prsp.candidate_fence_token());
        ureq.set_reason("commit_reconnect_failed");
        glrpc::UnbindPlayerResponse ursp;
        GatewayLogicClient::Instance().UnbindPlayer(prsp.gamelogic_instance_id(), ureq, &ursp);
        return FailReconnectRsp(rsp,
                                crsp.message().empty() ? "commit reconnect failed" : crsp.message(),
                                response_frame);
    }

    // ---------- 5. 上报连接映射并填充重连路由与成功体 ----------
    if (SessionRpcClient::Instance().ready()) {
        SessionRpcClient::Instance().BindConnection(req.reconnect().player_id(), crsp.fence_token(),
                                                    gateway_instance_id, connection_id);
    }

    ApplyReconnectRouteOut(route_out, req.reconnect().player_id(), crsp);
    const bool on_map = brsp.on_map();
    FillReconnectSuccessBody(body, crsp, on_map);

    // ---------- 6. 可靠 Push 增量回放或全量状态快照恢复 ----------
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

/**
 * @brief Gateway 侧同步主动登出编排（在 PlayerSerialQueue 按玩家串行调用）。
 *
 * 严格顺序与安全约束：
 *   1. 身份完全以 GatewayConnRegistry 本机连接表为准，忽略客户端自报的 player_id/session/fence；
 *   2. 先向 GameLogic 发 UnbindPlayer(reason="logout")，确保在途玩法/地图占位/背包安全点先收口；
 *   3. Logic 解绑成功后，再调用 SessionService.LogoutV2 彻底销毁 Redis 会话；
 *   4. 只有当 logic_ok && session_ok（LogoutAuthoritativeOk）同时成立时，result->clear_bind 才为 true，
 *      调用方据此标记该连接已权威下线，防止半失败状态被误判为已登出。
 */
bool OrchestrateGatewayLogout(const std::string &gateway_instance_id, uint64_t connection_id,
                              const std::string &request_payload, std::string *response_frame,
                              GatewayLogoutResult *result) {
    (void)gateway_instance_id;
    GatewayLogoutResult local;
    GatewayLogoutResult *out = result ? result : &local;
    *out = GatewayLogoutResult{};

    // 统一收口：编码响应并按 LogoutAuthoritativeOk 策略计算是否允许清理本机绑定。
    auto finish = [&](game::GameResponse &rsp) -> bool {
        out->encoded = EncodeResponse(rsp, response_frame);
        out->clear_bind = LogoutAuthoritativeOk(*out);
        return out->encoded;
    };

    // ---------- 1. 解包并校验连接的可信身份绑定 ----------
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

    // ---------- 2. 先解绑 GameLogic（离图、清占位、落库安全点与背包） ----------
    out->logic_ok = true;
    if (!LogoutUnbindLogic(bind, player_id, session_id, fence, gateway_instance_id, &rsp)) {
        out->logic_ok = false;
        return finish(rsp);
    }

    // ---------- 3. 再销毁 Session（Redis 删会话并移出在线集） ----------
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

    // ---------- 4. 双方均成功，回包并置 clear_bind=true ----------
    rsp.set_ok(true);
    rsp.set_error_code("OK");
    rsp.set_message(body.message());
    LOG_INFO << "Gateway logout orchestrated player=" << player_id
             << " logic=" << bind.gamelogic_instance_id << " map=" << bind.map_instance_id
             << " conn=" << connection_id;
    return finish(rsp);
}

namespace 
{

    /**
     * @brief 将同步认证/重连编排安全卸载到 RpcOffloadPool 执行。
     *
     * 先在 PlayerSerialQueue 上调用 MarkAsyncInFlight 占住该 shard_key，避免同玩家的 Logout 或其他
     * 串行命令与本次登录/重连并发交错；若线程池投递失败则立即 ClearAsyncInFlight 释放槽位。
     */
    template <typename Fn> bool LaunchRpcOffload(uint64_t shard_key, Fn fn) 
    {
        PlayerSerialQueue::Instance().MarkAsyncInFlight(shard_key);
        auto heap = std::make_shared<Fn>(std::move(fn));
        if (!RpcOffloadPool::Instance().TryPostFast([heap]() { (*heap)(); })) 
        {
            PlayerSerialQueue::Instance().ClearAsyncInFlight(shard_key);
            return false;
        }
        return true;
    }

}  // namespace

/**
 * @brief 异步登录入口：将 OrchestrateGatewayLogin 卸载到 RpcOffloadPool 执行。
 *
 * 返回 true 仅表示任务已成功入池；编排完成后在 offload 线程直接调用 done 写回连接并清理
 * AsyncInFlight（回包不再绕回 PlayerSerialQueue，避免高并发登录/重连排队超时）。
 */
bool BeginOrchestrateGatewayLogin(const std::string &gateway_instance_id, uint64_t connection_id,
                                  const std::string &request_payload, uint64_t shard_key,
                                  GatewayAuthDone done) 
{
    if (!done)
        return false;
    return LaunchRpcOffload(shard_key, [gateway_instance_id, connection_id, request_payload,shard_key, done = std::move(done)]() mutable 
        {
            std::string out;
            GatewayLoginRoute route;
            // 提取 device_id 用于压测机器人登录波次统计（非压测设备为空操作）。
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

/**
 * @brief 异步注册入口：将 OrchestrateGatewayRegister 卸载到 RpcOffloadPool 执行。
 *
 * 不占 Login/Reconnect 的 GatewayAuthFlow 槽位，完成后在同一 offload 线程直接回调 done。
 */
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

/**
 * @brief 异步重连入口：将 OrchestrateGatewayReconnect 卸载到 RpcOffloadPool 执行。
 *
 * 与登录一致：在 offload 线程直接回调 done（先发 ReconnectRsp，再补发 pending_push_payloads），
 * 随后释放 PlayerSerialQueue 的 AsyncInFlight 标记。
 */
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
