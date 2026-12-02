/**
 * @file GatewayEnterMapOrchestrator.cpp
 * @brief 进图编排。同步函数在 offload 线程调用；Begin 只负责把任务丢进 RpcOffloadPool。
 *
 * 成功后的粘性路由由调用方 ApplyRoute。摘流拒绝发生在入站关卡，不在这里。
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

#include "GatewayEnterMapInternal.h"

namespace gameproto {

namespace {

// Prepare 失败和 Import 失败用同一份解冻请求：从 prepare 拷贝，改回源 Logic，清掉 transfer。
void ThawSourceFromPrepare(const glrpc::BindPlayerRequest &prep, const SessionHandle &sticky,
                           const std::string &from_logic) {
    glrpc::BindPlayerRequest thaw = prep;
    thaw.set_gamelogic_instance_id(from_logic);
    thaw.set_transfer_id("");
    thaw.set_map_instance_id(sticky.map_instance_id);
    thaw.set_map_owner_epoch(sticky.owner_epoch);
    glrpc::BindPlayerResponse tr;
    GatewayAuthClients::Instance().BindPlayer(from_logic, thaw, &tr);
}

bool BeginCrossOwnerTransfer(const SessionHandle &sticky, const game::GameRequest &req,
                             std::string *response_frame, const std::string &from_logic,
                             const std::string &target_logic, uint64_t map_id, uint64_t epoch,
                             const std::string &gw_id, bool sess_rpc, bool sess_local,
                             std::string *transfer_id) {
    if (!sess_rpc && !sess_local)
        return FailEnter(req, "session not ready for transfer", response_frame);
    if (sess_rpc) {
        sess::BeginPlayerTransferRequest breq;
        breq.set_player_id(sticky.player_id);
        breq.set_fence_token(sticky.fence_token);
        breq.set_expected_route_version(sticky.route_version);
        breq.set_from_gamelogic_instance_id(from_logic);
        breq.set_to_gamelogic_instance_id(target_logic);
        breq.set_map_instance_id(map_id);
        breq.set_map_owner_epoch(epoch);
        breq.set_gateway_instance_id(gw_id);
        sess::BeginPlayerTransferResponse brsp;
        if (!GatewayAuthClients::Instance().BeginPlayerTransfer(breq, &brsp) || !brsp.ok()) {
            return FailEnter(req, brsp.message().empty() ? "begin transfer failed" : brsp.message(),
                             response_frame, brsp.error_code());
        }
        *transfer_id = brsp.transfer_id();
        return true;
    }
    SessionStore::TransferBeginIn in;
    in.player_id = sticky.player_id;
    in.fence_token = sticky.fence_token;
    in.expected_route_version = sticky.route_version;
    in.from_logic = from_logic;
    in.to_logic = target_logic;
    in.map_instance_id = map_id;
    in.map_owner_epoch = epoch;
    in.gateway_instance_id = gw_id;
    SessionStore::TransferBeginOut out;
    ISessionStore &sessions_4 = SessionStore::Instance();
    if (!sessions_4.BeginPlayerTransfer(in, &out) || !out.ok)
        return FailEnter(req, out.message.empty() ? "begin transfer failed" : out.message,
                         response_frame, out.error_code);
    *transfer_id = out.transfer_id;
    return true;
}

bool FreezeAndExportSource(const SessionHandle &sticky, const game::GameRequest &req,
                           std::string *response_frame, const std::string &from_logic,
                           const std::string &target_logic, uint64_t map_id, uint64_t epoch,
                           const std::string &transfer_id,
                           glrpc::ExportPlayerSnapshotResponse *xrsp) {
    glrpc::FreezePlayerRequest freq;
    freq.set_player_id(sticky.player_id);
    freq.set_session_id(sticky.session_id);
    freq.set_fence_token(sticky.fence_token);
    freq.set_transfer_id(transfer_id);
    freq.set_reason("enter_map_transfer");
    freq.set_idempotency_key(transfer_id + ":freeze");
    glrpc::FreezePlayerResponse frsp;
    if (!GatewayAuthClients::Instance().FreezePlayer(from_logic, freq, &frsp) || !frsp.ok()) {
        AbortTransfer(sticky.player_id, sticky.fence_token, transfer_id, from_logic);
        return FailEnter(req, frsp.message().empty() ? "freeze failed" : frsp.message(),
                         response_frame, frsp.error_code());
    }
    // EXPORT_SNAPSHOT（Source 已 Freeze）
    glrpc::ExportPlayerSnapshotRequest xreq;
    xreq.set_player_id(sticky.player_id);
    xreq.set_session_id(sticky.session_id);
    xreq.set_fence_token(sticky.fence_token);
    xreq.set_transfer_id(transfer_id);
    xreq.set_target_gamelogic_id(target_logic);
    xreq.set_target_map_instance_id(map_id);
    xreq.set_target_owner_epoch(epoch);
    xreq.set_idempotency_key(transfer_id + ":export");
    if (!GatewayAuthClients::Instance().ExportPlayerSnapshot(from_logic, xreq, xrsp) ||
        !xrsp->ok() || !xrsp->has_snapshot()) {
        AbortTransfer(sticky.player_id, sticky.fence_token, transfer_id, from_logic);
        return FailEnter(req, xrsp->message().empty() ? "export snapshot failed" : xrsp->message(),
                         response_frame, xrsp->error_code());
    }
    return true;
}

bool PrepareBindAndImport(const SessionHandle &sticky, const game::GameRequest &req,
                          std::string *response_frame, const std::string &from_logic,
                          const std::string &target_logic, uint64_t map_id, uint64_t epoch,
                          const std::string &gw_id, const std::string &transfer_id,
                          const glrpc::ExportPlayerSnapshotResponse &xrsp) {
    glrpc::BindPlayerRequest prep;
    prep.set_request_id(sticky.connection_id);
    prep.set_player_id(sticky.player_id);
    prep.set_session_id(sticky.session_id);
    prep.set_fence_token(sticky.fence_token);
    prep.set_gamelogic_instance_id(target_logic);
    prep.set_map_instance_id(map_id);
    prep.set_map_owner_epoch(epoch);
    prep.set_route_version(sticky.route_version);
    prep.set_gateway_instance_id(gw_id);
    prep.set_generation(sticky.generation);
    prep.set_transfer_id(transfer_id);
    prep.set_idempotency_key(transfer_id + ":prepare");
    glrpc::BindPlayerResponse prsp;
    if (!GatewayAuthClients::Instance().BindPlayer(target_logic, prep, &prsp) || !prsp.ok()) {
        AbortTransfer(sticky.player_id, sticky.fence_token, transfer_id, from_logic);
        // 尝试解冻旧 Logic：再次 Bind 同 gen
        ThawSourceFromPrepare(prep, sticky, from_logic);
        return FailEnter(req, prsp.message().empty() ? "prepare/bind failed" : prsp.message(),
                         response_frame, prsp.error_code());
    }
    // IMPORT_TARGET → TARGET_READY（路由切换前必须成功）
    glrpc::ImportPlayerSnapshotRequest ireq;
    *ireq.mutable_snapshot() = xrsp.snapshot();
    ireq.set_idempotency_key(transfer_id + ":import");
    glrpc::ImportPlayerSnapshotResponse irsp;
    if (!GatewayAuthClients::Instance().ImportPlayerSnapshot(target_logic, ireq, &irsp) ||
        !irsp.ok()) {
        AbortTransfer(sticky.player_id, sticky.fence_token, transfer_id, from_logic);
        glrpc::UnbindPlayerRequest ureq;
        ureq.set_player_id(sticky.player_id);
        ureq.set_session_id(sticky.session_id);
        ureq.set_fence_token(sticky.fence_token);
        ureq.set_reason("import_rollback");
        glrpc::UnbindPlayerResponse ursp;
        GatewayAuthClients::Instance().UnbindPlayer(target_logic, ureq, &ursp);
        ThawSourceFromPrepare(prep, sticky, from_logic);
        return FailEnter(req, irsp.message().empty() ? "import snapshot failed" : irsp.message(),
                         response_frame, irsp.error_code());
    }
    static std::atomic<uint32_t> import_logs{0};
    if ((import_logs.fetch_add(1, std::memory_order_relaxed) & 31) == 0)
        LOG_INFO << "EnterMap snapshot imported player=" << sticky.player_id
                 << " transfer=" << transfer_id << " idempotent=" << irsp.already_applied();
    return true;
}

// Commit 失败的解冻不是从 prepare 拷贝，字段集合和 Prepare/Import 的解冻不同，单独保留。
// 本地 SessionStore 的 Commit 失败只 AbortTransfer，不解冻、不 Unbind。
bool CommitCrossOwnerTransfer(const SessionHandle &sticky, const game::GameRequest &req,
                              std::string *response_frame, SessionHandle *route_out,
                              const std::string &from_logic, const std::string &target_logic,
                              uint64_t map_id, uint64_t epoch, const std::string &gw_id,
                              const std::string &transfer_id, bool sess_rpc,
                              uint64_t *committed_rv) {
    if (sess_rpc) {
        sess::CommitPlayerTransferRequest creq;
        creq.set_player_id(sticky.player_id);
        creq.set_fence_token(sticky.fence_token);
        creq.set_transfer_id(transfer_id);
        creq.set_to_gamelogic_instance_id(target_logic);
        creq.set_map_instance_id(map_id);
        creq.set_map_owner_epoch(epoch);
        creq.set_gateway_instance_id(gw_id);
        sess::CommitPlayerTransferResponse crsp;
        if (!GatewayAuthClients::Instance().CommitPlayerTransfer(creq, &crsp) || !crsp.ok()) {
            AbortTransfer(sticky.player_id, sticky.fence_token, transfer_id, from_logic);
            glrpc::UnbindPlayerRequest ureq;
            ureq.set_player_id(sticky.player_id);
            ureq.set_session_id(sticky.session_id);
            ureq.set_fence_token(sticky.fence_token);
            ureq.set_reason("prepare_rollback");
            glrpc::UnbindPlayerResponse ursp;
            GatewayAuthClients::Instance().UnbindPlayer(target_logic, ureq, &ursp);
            glrpc::BindPlayerRequest thaw;
            thaw.set_player_id(sticky.player_id);
            thaw.set_session_id(sticky.session_id);
            thaw.set_fence_token(sticky.fence_token);
            thaw.set_gamelogic_instance_id(from_logic);
            thaw.set_map_instance_id(sticky.map_instance_id);
            thaw.set_map_owner_epoch(sticky.owner_epoch);
            thaw.set_route_version(sticky.route_version);
            thaw.set_gateway_instance_id(gw_id);
            thaw.set_generation(sticky.generation);
            glrpc::BindPlayerResponse tr;
            GatewayAuthClients::Instance().BindPlayer(from_logic, thaw, &tr);
            return FailEnter(req, crsp.message().empty() ? "commit transfer failed" : crsp.message(),
                             response_frame);
        }
        *committed_rv = crsp.route_version();
        if (route_out) {
            route_out->gamelogic_instance_id = crsp.gamelogic_instance_id();
            route_out->map_instance_id = crsp.map_instance_id();
            route_out->owner_epoch = crsp.map_owner_epoch();
            route_out->route_version = *committed_rv;
        }
        return true;
    }
    SessionStore::TransferCommitIn cin;
    cin.player_id = sticky.player_id;
    cin.fence_token = sticky.fence_token;
    cin.transfer_id = transfer_id;
    cin.to_logic = target_logic;
    cin.map_instance_id = map_id;
    cin.map_owner_epoch = epoch;
    cin.gateway_instance_id = gw_id;
    SessionStore::TransferCommitOut cout;
    ISessionStore &sessions_3 = SessionStore::Instance();
    if (!sessions_3.CommitPlayerTransfer(cin, &cout) || !cout.ok) {
        AbortTransfer(sticky.player_id, sticky.fence_token, transfer_id, from_logic);
        return FailEnter(req, cout.message.empty() ? "commit failed" : cout.message, response_frame);
    }
    *committed_rv = cout.route_version;
    if (route_out) {
        route_out->gamelogic_instance_id = cout.gamelogic_instance_id;
        route_out->map_instance_id = cout.map_instance_id;
        route_out->owner_epoch = cout.map_owner_epoch;
        route_out->route_version = *committed_rv;
    }
    return true;
}

// 同 Owner：Gateway 写权威 Session 路由，避免 Logic 在 brpc yield 后二次 Update 踩 fence。
bool UpdateSameOwnerRoute(const SessionHandle &sticky, const game::GameRequest &req,
                          std::string *response_frame, SessionHandle *route_out,
                          const std::string &target_logic, uint64_t map_id, uint64_t epoch,
                          const std::string &gw_id) {
    uint64_t new_rv = 0;
    ISessionStore &sessions_2 = SessionStore::Instance();
    if (GatewayAuthClients::Instance().ready()) {
        sess::UpdatePlayerRouteRequest ureq;
        ureq.set_player_id(sticky.player_id);
        ureq.set_fence_token(sticky.fence_token);
        ureq.set_gamelogic_instance_id(target_logic);
        ureq.set_map_instance_id(map_id);
        ureq.set_map_owner_epoch(epoch);
        ureq.set_route_version(0);  // Lua：auto cur+1
        ureq.set_gateway_instance_id(gw_id);
        sess::UpdatePlayerRouteResponse ursp;
        if (!GatewayAuthClients::Instance().UpdatePlayerRoute(ureq, &ursp)) {
            return FailEnter(req, ursp.message().empty() ? "update route failed" : ursp.message(),
                             response_frame);
        }
        new_rv = ursp.route_version();
    } else if (sessions_2.Available()) {
        std::string uerr;
        ISessionStore &sessions_1 = SessionStore::Instance();
        if (!sessions_1.UpdatePlayerRoute(sticky.player_id, sticky.fence_token, target_logic, map_id,
                                          epoch, 0, gw_id, "", &new_rv, &uerr)) {
            return FailEnter(req, uerr.empty() ? "update route failed" : uerr, response_frame);
        }
    } else {
        return FailEnter(req, "session not ready for route update", response_frame);
    }
    if (route_out) {
        route_out->gamelogic_instance_id = target_logic;
        route_out->map_instance_id = map_id;
        route_out->owner_epoch = epoch;
        route_out->route_version = new_rv;
    }
    return true;
}

// Commit 已成功时 Dispatch 失败不回滚 Session。EnterMap 可以幂等重试。
bool DispatchEnterMap(const SessionHandle &sticky, const game::GameRequest &req,
                      const std::string &request_payload, std::string *response_frame,
                      SessionHandle *route_out, const std::string &target_logic, uint64_t map_id,
                      uint64_t epoch, uint64_t placement_rv, bool cross) {
    SessionHandle dispatch_h = sticky;
    if (route_out) {
        dispatch_h = *route_out;
        dispatch_h.player_id = sticky.player_id;
        dispatch_h.session_id = sticky.session_id;
        dispatch_h.fence_token = sticky.fence_token;
        dispatch_h.generation = sticky.generation;
        dispatch_h.connection_id = sticky.connection_id;
    }
    // 权威目标以 Resolve/Transfer 为准，避免 Commit 回填空字段时打到错误 Logic
    dispatch_h.gamelogic_instance_id = target_logic;
    dispatch_h.map_instance_id = map_id;
    dispatch_h.owner_epoch = epoch;
    if (placement_rv != 0)
        dispatch_h.route_version = placement_rv;

    glrpc::ClientCommand cmd;
    cmd.set_request_id(sticky.connection_id);
    cmd.set_player_id(sticky.player_id);
    cmd.set_session_id(sticky.session_id);
    cmd.set_fence_token(sticky.fence_token);
    cmd.set_gamelogic_instance_id(dispatch_h.gamelogic_instance_id);
    cmd.set_map_instance_id(map_id);
    cmd.set_map_owner_epoch(epoch);
    cmd.set_route_version(dispatch_h.route_version);
    cmd.set_generation(sticky.generation);
    cmd.set_payload(request_payload);
    cmd.set_message_type("enter_map");
    cmd.set_client_seq(req.seq());
    cmd.set_deadline_ms(3000);
    glrpc::CommandResult result;
    if (!GatewayAuthClients::Instance().Dispatch(dispatch_h.gamelogic_instance_id, cmd, &result) ||
        !result.ok()) {
        if (cross) {
            LOG_WARN << "EnterMap dispatch after commit failed player=" << sticky.player_id
                     << " msg=" << result.message();
        }
        if (!result.response_frame().empty()) {
            *response_frame = result.response_frame();
            return false;
        }
        const std::string &why =
            result.message().empty() ? std::string("enter_map dispatch failed") : result.message();
        std::string code;
        if (why.find("session_id mismatch") != std::string::npos ||
            why.find("fence_token") != std::string::npos ||
            why.find("generation rejected") != std::string::npos)
            code = gameproto::kErrFenceStale;
        else if (why.find("overload") != std::string::npos ||
                 why.find("queue full") != std::string::npos)
            code = gameproto::kErrOverloaded;
        return FailEnter(req, why, response_frame, code);
    }
    *response_frame = result.response_frame();
    return true;
}

// 从 EnterMapRsp 刷新路由（同 Owner 路径也会 UpdatePlayerRoute）。
void RefreshRouteFromEnterReply(const std::string &response_frame, SessionHandle *route_out) {
    std::string buf = response_frame;
    std::string payload;
    if (DecodeOneFrame(&buf, &payload) == FrameDecodeResult::Complete) {
        game::GameResponse gr;
        if (gr.ParseFromString(payload) && gr.ok() && gr.has_enter_map() && gr.enter_map().ok() &&
            route_out) {
            if (!gr.enter_map().gamelogic_instance_id().empty())
                route_out->gamelogic_instance_id = gr.enter_map().gamelogic_instance_id();
            if (gr.enter_map().map_instance_id() != 0)
                route_out->map_instance_id = gr.enter_map().map_instance_id();
            if (gr.enter_map().owner_epoch() != 0)
                route_out->owner_epoch = gr.enter_map().owner_epoch();
            // Session routeVersion 才是 Transfer 的 fence；不要被 Placement 实例 rv 覆盖。
            if (route_out->route_version == 0 && gr.enter_map().route_version() != 0)
                route_out->route_version = gr.enter_map().route_version();
        }
    }
}

void FinalizeUnbindSource(const SessionHandle &sticky, const std::string &from_logic,
                          const std::string &transfer_id) {
    glrpc::UnbindPlayerRequest ureq;
    ureq.set_player_id(sticky.player_id);
    ureq.set_session_id(sticky.session_id);
    ureq.set_fence_token(sticky.fence_token);
    ureq.set_reason("transfer_finalize");
    ureq.set_idempotency_key(transfer_id + ":finalize");
    glrpc::UnbindPlayerResponse ursp;
    if (!GatewayAuthClients::Instance().UnbindPlayer(from_logic, ureq, &ursp)) {
        LOG_WARN << "FinalizeUnbind timeout/fail player=" << sticky.player_id
                 << " old=" << from_logic << " (Session already on new owner; no dual-write)";
    }
}

}  // namespace

// 在 offload 线程调用。ResolveTarget 向 Session 要 Owner。
// 同 Owner 直接 Dispatch；跨 Owner 走 Transfer，失败中止这次迁移。
// 成功把新路由写进 route_out。失败不改调用方手里原来的粘性路由。
bool OrchestrateGatewayEnterMap(const SessionHandle &sticky, const std::string &request_payload,
                                std::string *response_frame, SessionHandle *route_out) {
    if (route_out)
        *route_out = sticky;
    game::GameRequest req;
    if (!req.ParseFromString(request_payload) || !req.has_enter_map()) {
        game::GameResponse rsp;
        rsp.set_ok(false);
        rsp.set_message("invalid enter_map");
        std::string raw;
        return rsp.SerializeToString(&raw) && EncodeFrame(raw, response_frame);
    }
    if (sticky.player_id == 0 || sticky.fence_token.empty() ||
        sticky.gamelogic_instance_id.empty()) {
        return FailEnter(req, "unauthenticated_or_no_route", response_frame);
    }
    auto enter_budget = LoginAdmission::StagePermit::Try(LoginAdmission::Stage::Enter, false);
    if (!enter_budget)
        return FailEnter(req, "login admission", response_frame, gameproto::kErrOverloaded);

    std::string target_logic;
    uint64_t map_id = 0, epoch = 0, placement_rv = 0;
    std::string err;
    std::string err_code;
    const auto &enter = req.enter_map();
    if (!ResolveTarget(enter, sticky.player_id, &target_logic, &map_id, &epoch, &placement_rv, &err,
                       &err_code)) {
        LOG_WARN << "EnterMap resolve fail player=" << sticky.player_id
                 << " tpl=" << enter.map_template_id() << " req_line=" << enter.line_no()
                 << " req_inst=" << enter.map_instance_id() << " code=" << err_code
                 << " msg=" << err;
        return FailEnter(req, err, response_frame, err_code);
    }
    static std::atomic<uint32_t> resolve_logs{0};
    if ((resolve_logs.fetch_add(1, std::memory_order_relaxed) & 31) == 0)
        LOG_INFO << "EnterMap resolve player=" << sticky.player_id
                 << " tpl=" << enter.map_template_id() << " req_line=" << enter.line_no()
                 << " req_inst=" << enter.map_instance_id() << " -> inst=" << map_id
                 << " logic=" << target_logic;

    const std::string &from_logic = sticky.gamelogic_instance_id;
    const bool cross = (target_logic != from_logic);
    const std::string gw_id =
        GatewayIdentity::Instance().ready() ? GatewayIdentity::Instance().id() : std::string();

    std::string transfer_id;
    if (cross) {
        const bool sess_rpc = GatewayAuthClients::Instance().ready();
        ISessionStore &sessions_5 = SessionStore::Instance();
        const bool sess_local = sessions_5.Available();
        glrpc::ExportPlayerSnapshotResponse xrsp;
        if (!BeginCrossOwnerTransfer(sticky, req, response_frame, from_logic, target_logic, map_id,
                                     epoch, gw_id, sess_rpc, sess_local, &transfer_id))
            return false;
        if (!FreezeAndExportSource(sticky, req, response_frame, from_logic, target_logic, map_id,
                                   epoch, transfer_id, &xrsp))
            return false;
        if (!PrepareBindAndImport(sticky, req, response_frame, from_logic, target_logic, map_id,
                                  epoch, gw_id, transfer_id, xrsp))
            return false;
        uint64_t committed_rv = 0;
        if (!CommitCrossOwnerTransfer(sticky, req, response_frame, route_out, from_logic,
                                     target_logic, map_id, epoch, gw_id, transfer_id, sess_rpc,
                                     &committed_rv))
            return false;
        static std::atomic<uint32_t> transfer_logs{0};
        if ((transfer_logs.fetch_add(1, std::memory_order_relaxed) & 31) == 0)
            LOG_INFO << "EnterMap transfer committed player=" << sticky.player_id
                     << " from=" << from_logic << " to=" << target_logic
                     << " transfer=" << transfer_id << " rv=" << committed_rv;
    } else if (!UpdateSameOwnerRoute(sticky, req, response_frame, route_out, target_logic, map_id,
                                    epoch, gw_id)) {
        return false;
    }

    // Dispatch EnterMap 到（新）Owner；禁止在未 Bind 时直达
    if (!DispatchEnterMap(sticky, req, request_payload, response_frame, route_out, target_logic,
                          map_id, epoch, placement_rv, cross))
        return false;
    RefreshRouteFromEnterReply(*response_frame, route_out);
    if (cross)
        FinalizeUnbindSource(sticky, from_logic, transfer_id);
    return true;
}

// 占住这个玩家的串行队列名额，RPC 和 done 都在 offload 上。回包不进玩家队列。
bool BeginOrchestrateGatewayEnterMap(const SessionHandle &sticky,
                                     const std::string &request_payload, GatewayEnterMapDone done) {
    if (!done)
        return false;
    const uint64_t shard_key = sticky.player_id;
    PlayerSerialQueue::Instance().MarkAsyncInFlight(shard_key);
    struct Holder {
        SessionHandle sticky;
        std::string payload;
        uint64_t shard_key = 0;
        GatewayEnterMapDone done;
    };
    auto h = std::make_shared<Holder>();
    h->sticky = sticky;
    h->payload = request_payload;
    h->shard_key = shard_key;
    h->done = std::move(done);
    if (!RpcOffloadPool::Instance().TryPost([h]() {
            std::string out;
            SessionHandle route = h->sticky;
            const auto rpc_t0 = std::chrono::steady_clock::now();
            const bool ok = OrchestrateGatewayEnterMap(h->sticky, h->payload, &out, &route);
            NotePktStage("enter_map", "rpc",
                         std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - rpc_t0)
                             .count(),
                         h->sticky.connection_id, h->sticky.player_id, 0, 0, 0);
            // 回包直接写回这条连接，不等玩家队列。队列卡住时客户端收不到 seq，
            // 只会看到先进去的 enter_map_notify，然后把请求判超时。
            EnsureEnterReplyFrame(h->payload, ok, &out);
            static std::atomic<uint32_t> reply_logs{0};
            if ((reply_logs.fetch_add(1, std::memory_order_relaxed) & 31) == 0)
                LOG_INFO << "EnterMap reply player=" << h->sticky.player_id
                         << " conn=" << h->sticky.connection_id << " seq=" << FrameSeq(out)
                         << " bytes=" << out.size() << " ok=" << ok
                         << " map=" << route.map_instance_id;
            if (h->done)
                h->done(ok, std::move(out), std::move(route));
            PlayerSerialQueue::Instance().ClearAsyncInFlight(h->shard_key);
        })) {
        PlayerSerialQueue::Instance().ClearAsyncInFlight(shard_key);
        return false;
    }
    return true;
}

}  // namespace gameproto
