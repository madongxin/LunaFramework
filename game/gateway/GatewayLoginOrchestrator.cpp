/**
 * @file GatewayLoginOrchestrator.cpp
 * @brief Gateway 侧登录（Login）、注册（Register）、登出及异步入口；同步重连见 GatewayReconnectOrchestrator.cpp。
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
#include "GatewayAuthResponse.h"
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
#include "RpcOffloadPool.h"
#include "SessionRpcClient.h"
#include "game.pb.h"

#include "session.pb.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <utility>
#include <vector>

namespace gameproto {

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
    return EncodeGatewayAuthResponse(rsp, frame, conn_id);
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
        return EncodeGatewayAuthResponse(rsp, response_frame, connection_id);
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
    return EncodeGatewayAuthResponse(rsp, response_frame, connection_id);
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
        return EncodeGatewayAuthResponse(rsp, response_frame);
    }
    rsp.set_seq(req.seq());
    auto *body = rsp.mutable_register_();
    if (!GatewayAuthClient::Instance().ready()) {
        body->set_ok(false);
        body->set_message("auth client not ready");
        rsp.set_ok(false);
        rsp.set_message(body->message());
        return EncodeGatewayAuthResponse(rsp, response_frame);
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
        return EncodeGatewayAuthResponse(rsp, response_frame);
    }

    body->set_ok(true);
    body->set_message("ok");
    body->set_player_id(arsp.player_id());
    rsp.set_ok(true);
    rsp.set_message("ok");
    return EncodeGatewayAuthResponse(rsp, response_frame);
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
        out->encoded = EncodeGatewayAuthResponse(rsp, response_frame);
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
