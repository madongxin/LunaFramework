/**
 * @file GatewayReconnect.cpp
 * @brief 两阶段重连、可靠推送回放与全量快照补发。
 */
#include "GatewayAuth.h"
#include "GatewayAuthInternal.h"

#include "GatewayAuthResponse.h"
#include "GatewayLogicClient.h"
#include "GatewaySessionClient.h"
#include "Logging.h"
#include "SessionRpcClient.h"
#include "LoginAdmission.h"
#include "MaintenanceGate.h"
#include "PacketTiming.h"
#include "PushReplayCache.h"
#include "PushReplayStore.h"
#include "TraceContext.h"

#include <chrono>
#include <utility>
#include <vector>

namespace gateway {

using gameproto::EncodeGatewayAuthResponse;
using gameproto::GatewayLoginRoute;
namespace {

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
    return EncodeGatewayAuthResponse(rsp, frame);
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

}  // namespace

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
bool Reconnect(const std::string &gateway_instance_id, uint64_t connection_id,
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
        return EncodeGatewayAuthResponse(rsp, response_frame);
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
    return EncodeGatewayAuthResponse(rsp, response_frame);
}

/**
 * @brief 异步重连入口：将 Reconnect 投递到 RpcWorkerPool 执行。
 *
 * 与登录一致：在工作线程直接回调 done（先发 ReconnectRsp，再补发 pending_push_payloads），
 * 随后释放 PlayerSerialQueue 的 AsyncInFlight 标记。
 */
bool ReconnectAsync(const std::string &gateway_instance_id, uint64_t connection_id,
                    const std::string &request_payload, uint64_t shard_key, AuthDone done) {
    if (!done)
        return false;
    return internal::LaunchRpcWork(
        shard_key, [gateway_instance_id, connection_id, request_payload, shard_key,
                    done = std::move(done)]() mutable {
            std::string out;
            GatewayLoginRoute route;
            const auto rpc_t0 = std::chrono::steady_clock::now();
            const bool ok =
                Reconnect(gateway_instance_id, connection_id, request_payload, &out, &route);
            NotePktStage("reconnect", "rpc",
                         std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - rpc_t0)
                             .count(),
                         connection_id, 0, 0, 0, 0);
            done(ok, std::move(out), std::move(route));
            PlayerSerialQueue::Instance().ClearAsyncInFlight(shard_key);
        });
}

}  // namespace gateway
