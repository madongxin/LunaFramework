/**
 * @file SessionServiceImpl.cpp
 * @brief SessionServiceImpl 会话生命周期 RPC 实现：AcquireSession / MarkDisconnectedV2 /
 *        Reconnect 两阶段 / LogoutV2 / Kick / 顶号恢复与通知，以及遗留兼容入口。
 *
 * 场景/分线/Placement 调度见 SessionServiceScene.cpp；
 * 玩家路由更新与跨 Logic 迁移见 SessionServiceRoute.cpp。
 */
#include "SessionServiceImpl.h"
#include "SessionServiceImplInternal.h"

#include "GatewayPushClient.h"
#include "HealthyLogicOwners.h"
#include "Logging.h"
#include "OpsMetrics.h"
#include "SessionStore.h"

#include <brpc/controller.h>

#include <chrono>
#include <mutex>

namespace session_service_internal {

void RefreshHealthyLogicOwnersHot() {
    using clock = std::chrono::steady_clock;
    static std::mutex mu;
    static clock::time_point last{};
    const auto now = clock::now();
    {
        std::lock_guard<std::mutex> lk(mu);
        if (last.time_since_epoch().count() != 0 && now - last < std::chrono::seconds(1))
            return;
    }
    const HealthyLogicRefreshResult r = RefreshHealthyLogicOwners();
    if (r.status != HealthyLogicRefreshStatus::kApplied)
        return;
    std::lock_guard<std::mutex> lk(mu);
    last = now;
}

}  // namespace session_service_internal

namespace {

void FillAcquirePb(const AcquireSessionResult &out, sess::AcquireSessionResponse *response) {
    if (!response)
        return;
    response->set_ok(out.ok);
    response->set_message(out.message);
    response->set_error_code(out.error_code);
    response->set_session_id(out.session_id);
    response->set_fence_token(out.fence_token);
    response->set_generation(out.generation);
    response->set_gamelogic_instance_id(out.gamelogic_instance_id);
    response->set_map_instance_id(out.map_instance_id);
    response->set_map_owner_epoch(out.map_owner_epoch);
    response->set_route_version(out.route_version);
    response->set_kicked_previous(out.kicked_previous);
    response->set_login_time_sec(out.login_time_sec);
    response->set_server_id(out.server_id);
    response->set_previous_gateway_instance_id(out.previous_gateway_instance_id);
    response->set_previous_session_id(out.previous_session_id);
    response->set_previous_generation(out.previous_generation);
    response->set_previous_fence_token(out.previous_fence_token);
    response->set_previous_device_id(out.previous_device_id);
    response->set_previous_gamelogic_instance_id(out.previous_gamelogic_instance_id);
    response->set_previous_map_instance_id(out.previous_map_instance_id);
    response->set_previous_map_owner_epoch(out.previous_map_owner_epoch);
    response->set_previous_route_version(out.previous_route_version);
    response->set_previous_server_id(out.previous_server_id);
    response->set_previous_login_time_sec(out.previous_login_time_sec);
}

}  // namespace

void SessionServiceImpl::AcquireSession(::google::protobuf::RpcController *controller,
                                        const ::sess::AcquireSessionRequest *request,
                                        ::sess::AcquireSessionResponse *response,
                                        ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    AcquireSessionInput in;
    in.account_id = request->account_id();
    in.player_id = request->player_id();
    in.device_id = request->device_id();
    in.server_id = request->server_id();
    in.ttl_sec = request->ttl_sec();
    in.kick_other_device = request->kick_other_device();
    in.gateway_instance_id = request->gateway_instance_id();
    in.preferred_gamelogic_instance_id = request->preferred_gamelogic_instance_id();
    in.operation_id = request->operation_id();
    session_service_internal::RefreshHealthyLogicOwnersHot();
    AcquireSessionResult out;
    SessionStore::Instance().AcquireSession(in, &out);
    FillAcquirePb(out, response);
}

void SessionServiceImpl::MarkDisconnectedV2(::google::protobuf::RpcController *controller,
                                            const ::sess::MarkDisconnectedRequest *request,
                                            ::sess::MarkDisconnectedResponse *response,
                                            ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    const bool ok = SessionStore::Instance().MarkDisconnected(
        request->player_id(), request->fence_token(), request->generation());
    response->set_ok(ok);
    response->set_message(ok ? "disconnected" : "ignored");
}

void SessionServiceImpl::ReconnectV2(::google::protobuf::RpcController *controller,
                                     const ::sess::ReconnectRequest *request,
                                     ::sess::ReconnectResponse *response,
                                     ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    ReconnectSessionInput in;
    in.player_id = request->player_id();
    in.session_id = request->session_id();
    in.reconnect_ticket = request->reconnect_ticket();
    in.gateway_instance_id = request->gateway_instance_id();
    in.last_server_seq = request->last_server_seq();
    in.operation_id = request->operation_id();
    AcquireSessionResult out;
    SessionRecord route;
    const bool ok = SessionStore::Instance().ReconnectSession(in, &out, &route);
    response->set_ok(ok && out.ok);
    response->set_message(out.message);
    response->set_session_id(out.session_id);
    response->set_fence_token(out.fence_token);
    response->set_generation(out.generation);
    if (response->ok()) {
        response->set_gamelogic_instance_id(route.gamelogic_instance_id);
        response->set_map_instance_id(route.map_instance_id);
        response->set_map_owner_epoch(route.map_owner_epoch);
        response->set_route_version(route.route_version);
        if (!request->gateway_instance_id().empty()) {
            SessionStore::Instance().BindConnection(request->player_id(), out.fence_token,
                                                    request->gateway_instance_id(), 0);
        }
    }
}

void SessionServiceImpl::PrepareReconnect(::google::protobuf::RpcController *controller,
                                          const ::sess::PrepareReconnectRequest *request,
                                          ::sess::PrepareReconnectResponse *response,
                                          ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    ReconnectSessionInput in;
    in.player_id = request->player_id();
    in.session_id = request->session_id();
    in.reconnect_ticket = request->reconnect_ticket();
    in.gateway_instance_id = request->gateway_instance_id();
    in.last_server_seq = request->last_server_seq();
    in.operation_id = request->operation_id();
    AcquireSessionResult out;
    const bool ok = SessionStore::Instance().PrepareReconnect(in, &out);
    response->set_ok(ok && out.ok);
    response->set_message(out.message);
    response->set_error_code(out.error_code);
    response->set_session_id(out.session_id);
    response->set_candidate_fence_token(out.fence_token);
    response->set_candidate_generation(out.generation);
    response->set_gamelogic_instance_id(out.gamelogic_instance_id);
    response->set_map_instance_id(out.map_instance_id);
    response->set_map_owner_epoch(out.map_owner_epoch);
    response->set_route_version(out.route_version);
    response->set_operation_id(request->operation_id());
}

void SessionServiceImpl::CommitReconnect(::google::protobuf::RpcController *controller,
                                         const ::sess::CommitReconnectRequest *request,
                                         ::sess::CommitReconnectResponse *response,
                                         ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    AcquireSessionResult out;
    const bool ok = SessionStore::Instance().CommitReconnect(
        request->player_id(), request->operation_id(), request->candidate_fence_token(),
        request->candidate_generation(), request->gateway_instance_id(), request->connection_id(),
        &out);
    response->set_ok(ok && out.ok);
    response->set_message(out.message);
    response->set_error_code(out.error_code);
    response->set_session_id(out.session_id);
    response->set_fence_token(out.fence_token);
    response->set_generation(out.generation);
    response->set_gamelogic_instance_id(out.gamelogic_instance_id);
    response->set_map_instance_id(out.map_instance_id);
    response->set_map_owner_epoch(out.map_owner_epoch);
    response->set_route_version(out.route_version);
    if (ok && out.ok && !out.previous_gateway_instance_id.empty() &&
        out.previous_connection_id != request->connection_id()) {
        GatewayPushClient::Instance().KickConnectionAsync(
            out.previous_gateway_instance_id, request->player_id(), out.previous_session_id,
            out.previous_generation, "SESSION_REPLACED");
    }
}

void SessionServiceImpl::AbortReconnect(::google::protobuf::RpcController *controller,
                                        const ::sess::AbortReconnectRequest *request,
                                        ::sess::AbortReconnectResponse *response,
                                        ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    const bool ok = SessionStore::Instance().AbortReconnect(
        request->player_id(), request->operation_id(), request->candidate_fence_token());
    response->set_ok(ok);
    response->set_message(ok ? "aborted" : "abort failed");
}

void SessionServiceImpl::GetSessionOperation(::google::protobuf::RpcController *controller,
                                             const ::sess::GetSessionOperationRequest *request,
                                             ::sess::GetSessionOperationResponse *response,
                                             ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    SessionOpStatus st = SessionOpStatus::NotFound;
    std::string kind;
    AcquireSessionResult out;
    if (!SessionStore::Instance().GetSessionOperation(request->operation_id(), &st, &kind, &out)) {
        response->set_ok(false);
        response->set_message("lookup failed");
        response->set_status("NOT_FOUND");
        return;
    }
    response->set_ok(true);
    if (st == SessionOpStatus::Pending) {
        response->set_status("PENDING");
        response->set_message("pending");
        return;
    }
    if (st == SessionOpStatus::NotFound) {
        response->set_status("NOT_FOUND");
        response->set_message("not found");
        return;
    }
    response->set_status("DONE");
    response->set_op_kind(kind);
    response->set_message("ok");
    response->set_result_ok(out.ok);
    response->set_result_message(out.message);
    response->set_error_code(out.error_code);
    response->set_session_id(out.session_id);
    response->set_fence_token(out.fence_token);
    response->set_generation(out.generation);
    response->set_gamelogic_instance_id(out.gamelogic_instance_id);
    response->set_map_instance_id(out.map_instance_id);
    response->set_map_owner_epoch(out.map_owner_epoch);
    response->set_route_version(out.route_version);
    response->set_kicked_previous(out.kicked_previous);
    response->set_login_time_sec(out.login_time_sec);
    response->set_server_id(out.server_id);
    response->set_previous_gateway_instance_id(out.previous_gateway_instance_id);
    response->set_previous_session_id(out.previous_session_id);
    response->set_previous_generation(out.previous_generation);
    response->set_previous_fence_token(out.previous_fence_token);
}

void SessionServiceImpl::LogoutV2(::google::protobuf::RpcController *controller,
                                  const ::sess::LogoutRequest *request,
                                  ::sess::LogoutResponse *response,
                                  ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    game::LogoutReq legacy;
    legacy.set_player_id(request->player_id());
    legacy.set_token(request->fence_token());
    game::LogoutRsp legacy_rsp;
    SessionStore::Instance().Logout(legacy, &legacy_rsp);
    response->set_ok(legacy_rsp.ok());
    response->set_message(legacy_rsp.message());
}

void SessionServiceImpl::Kick(::google::protobuf::RpcController *controller,
                              const ::sess::KickRequest *request, ::sess::KickResponse *response,
                              ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    SessionStore::KickResult kr;
    const bool ok = SessionStore::Instance().Kick(request->player_id(), request->reason(), &kr);
    response->set_ok(ok);
    response->set_message(ok ? "kicked" : (kr.message.empty() ? "kick failed" : kr.message));
    if (ok && !kr.old_gateway_id.empty()) {
        GatewayPushClient::Instance().KickConnectionAsync(kr.old_gateway_id, request->player_id(),
                                                          kr.old_session_id, kr.old_generation,
                                                          request->reason());
        OpsMetrics::Instance().IncKickGatewayAttempt();
    }
    LOG_INFO << "Kick player_id=" << request->player_id() << " ok=" << ok
             << " new_gen=" << kr.new_generation << " old_gw=" << kr.old_gateway_id
             << " reason=" << request->reason();
}

void SessionServiceImpl::RestorePreviousSession(
    ::google::protobuf::RpcController *controller,
    const ::sess::RestorePreviousSessionRequest *request,
    ::sess::RestorePreviousSessionResponse *response, ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    AcquireSessionResult prev;
    prev.previous_fence_token = request->previous_fence_token();
    prev.previous_session_id = request->previous_session_id();
    prev.previous_generation = request->previous_generation();
    prev.previous_gateway_instance_id = request->previous_gateway_instance_id();
    prev.previous_device_id = request->previous_device_id();
    prev.previous_gamelogic_instance_id = request->previous_gamelogic_instance_id();
    prev.previous_map_instance_id = request->previous_map_instance_id();
    prev.previous_map_owner_epoch = request->previous_map_owner_epoch();
    prev.previous_route_version = request->previous_route_version();
    prev.previous_server_id = request->previous_server_id();
    prev.previous_login_time_sec = request->previous_login_time_sec();
    std::string err;
    const bool ok = SessionStore::Instance().RestorePreviousSession(
        request->player_id(), request->current_fence_token(), prev, request->operation_id(), &err);
    response->set_ok(ok);
    response->set_message(ok ? "restored" : (err.empty() ? "restore failed" : err));
}

void SessionServiceImpl::NotifySessionReplaced(::google::protobuf::RpcController *controller,
                                               const ::sess::NotifySessionReplacedRequest *request,
                                               ::sess::NotifySessionReplacedResponse *response,
                                               ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->player_id() == 0 || request->previous_gateway_instance_id().empty()) {
        response->set_ok(false);
        response->set_message("invalid notify");
        return;
    }
    const std::string reason = request->reason().empty() ? "SESSION_REPLACED" : request->reason();
    GatewayPushClient::Instance().KickConnectionAsync(
        request->previous_gateway_instance_id(), request->player_id(),
        request->previous_session_id(), request->previous_generation(), reason);
    response->set_ok(true);
    response->set_message("kicked");
}

// ============================================================================
// 遗留兼容入口（仅保留供旧单测/兼容路径调用；正式流程走 Auth + AcquireSession）
// ============================================================================

void SessionServiceImpl::Login(::google::protobuf::RpcController *controller,
                               const ::game::LoginReq *request, ::game::LoginRsp *response,
                               ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    // 兼容旧调用；正确路径为 Gateway→Auth→AcquireSession
    SessionStore::Instance().Login(*request, response);
}

void SessionServiceImpl::Reconnect(::google::protobuf::RpcController *controller,
                                   const ::game::ReconnectReq *request,
                                   ::game::ReconnectRsp *response,
                                   ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    SessionStore::Instance().Reconnect(*request, response);
}

void SessionServiceImpl::Logout(::google::protobuf::RpcController *controller,
                                const ::game::LogoutReq *request, ::game::LogoutRsp *response,
                                ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    SessionStore::Instance().Logout(*request, response);
}

void SessionServiceImpl::ValidateToken(::google::protobuf::RpcController *controller,
                                       const ::sess::ValidateTokenReq *request,
                                       ::sess::ValidateTokenRsp *response,
                                       ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    std::string err;
    const bool ok =
        SessionStore::Instance().ValidateToken(request->player_id(), request->token(), &err);
    response->set_ok(ok);
    response->set_message(ok ? "ok" : err);
}

void SessionServiceImpl::BindConnection(::google::protobuf::RpcController *controller,
                                        const ::sess::BindConnectionReq *request,
                                        ::sess::BindConnectionRsp *response,
                                        ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    const bool ok = SessionStore::Instance().BindConnection(
        request->player_id(), request->token(), request->gateway_id(), request->connection_id());
    response->set_ok(ok);
    response->set_message(ok ? "ok" : "bind failed");
}

void SessionServiceImpl::MarkDisconnected(::google::protobuf::RpcController *controller,
                                          const ::sess::MarkDisconnectedReq *request,
                                          ::sess::MarkDisconnectedRsp *response,
                                          ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    const bool ok = SessionStore::Instance().MarkDisconnected(
        request->player_id(), request->token(), request->generation());
    response->set_ok(ok);
    response->set_message(ok ? "ok" : "ignored");
}
