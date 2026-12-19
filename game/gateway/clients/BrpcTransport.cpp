/**
 * @file BrpcTransport.cpp
 * @brief BrpcTransport 实现
 */
#include "BrpcTransport.h"
#include "GatewayLeaveRoute.h"

#include "BrpcChannelManager.h"
#include "ReplySink.h"
#include "SessionHandle.h"
#include "FormalMode.h"
#include "GameRequestTransport.h"
#include "GatewayConnRegistry.h"
#include "Logging.h"
#include "LogicFailoverGuard.h"
#include "PublicError.h"
#include "TcpConnection.h"
#include "TraceContext.h"
#include "MapInstanceRegistry.h"
#include "MapPlacement.h"
#include "MessageRoute.h"
#include "PlacementStore.h"
#include "ProtoFraming.h"
#include "SessionRpcClient.h"
#include "forward.pb.h"
#include "gamelogic_rpc.pb.h"
#include "game.pb.h"
#include "session.pb.h"

#include <brpc/channel.h>

#include <atomic>
#include <memory>
#include <sstream>

namespace {

std::atomic<uint64_t> g_dispatch_req_id{1};

std::string BuildErrorFrame(const std::string &request_payload, const std::string &message,
                            const std::string &error_code = {}) {
    game::GameRequest req;
    game::GameResponse rsp;
    if (req.ParseFromString(request_payload))
        rsp.set_seq(req.seq());
    rsp.set_ok(false);
    rsp.set_message(message);
    std::string code = error_code;
    if (code == "ERR_CLIENT_SEQ_OUT_OF_ORDER")
        code = "ERR_STALE_SEQ";
    if (code.empty() && message.compare(0, 4, "ERR_") == 0)
        code = message == "ERR_CLIENT_SEQ_OUT_OF_ORDER" ? "ERR_STALE_SEQ" : message;
    if (!code.empty())
        rsp.set_error_code(code);
    // 客户端按 MoveRsp 对序号。只有顶层 error_code 时，超时的那一侧仍会一直等。
    if (req.has_move()) {
        auto *mv = rsp.mutable_move();
        mv->set_ok(false);
        const std::string c = code.empty() ? message : code;
        mv->set_error_code(c);
        mv->set_message(c);
    }
    const char *cur_trace = GetLogTraceId();
    if (cur_trace && cur_trace[0] != '\0' && rsp.trace_id().empty())
        rsp.set_trace_id(cur_trace);
    gameproto::PromotePublicError(&rsp);
    std::string body;
    if (!rsp.SerializeToString(&body))
        return {};
    std::string frame;
    if (!gameproto::EncodeFrame(body, &frame))
        return {};
    return frame;
}

struct DispatchCallContext {
    brpc::Controller cntl;
    glrpc::ClientCommand req;
    glrpc::CommandResult rsp;
    std::shared_ptr<ReplySink> sink;
    std::string request_payload;
    std::string target_logic_id;
    std::string trace_id;
    uint64_t conn_id = 0;
    std::shared_ptr<brpc::Channel> channel_keep;  // 覆盖异步 RPC 生命周期
};

struct GlobalServiceForwardCallContext {
    brpc::Controller cntl;
    fwd::ForwardReq req;
    fwd::ForwardRsp rsp;
    std::shared_ptr<ReplySink> sink;
    std::string request_payload;
    std::string trace_id;
};

void ApplySnapshotRoute(const std::shared_ptr<ReplySink> &sink, const std::string &frame) {
    if (!sink)
        return;
    const auto conn = sink->tcp_connection();
    if (!conn)
        return;
    std::string buf = frame;
    std::string payload;
    if (gameproto::DecodeOneFrame(&buf, &payload) != gameproto::FrameDecodeResult::Complete)
        return;
    game::GameResponse gr;
    if (!gr.ParseFromString(payload) || !gr.ok() || !gr.has_full_snapshot())
        return;
    const auto &fs = gr.full_snapshot();
    if (!fs.ok() || fs.map_instance_id() == 0 || fs.gamelogic_instance_id().empty())
        return;
    GatewayConnRegistry::Instance().ApplyRoute(conn->id(), fs.gamelogic_instance_id(),
                                               fs.map_instance_id(), fs.owner_epoch(),
                                               fs.route_version());
}

void OnDispatchDone(DispatchCallContext *ctx) {
    std::unique_ptr<DispatchCallContext> guard(ctx);
    ScopedLogTrace tr(ctx->trace_id.c_str(), ctx->req.player_id());
    if (!ctx->sink)
        return;
    if (ctx->cntl.Failed()) {
        LOG_ERROR << "BrpcTransport Dispatch failed target=" << ctx->target_logic_id
                  << " err=" << ctx->cntl.ErrorText();
        LogicFailoverGuard::Instance().ReportRpcFailure(ctx->target_logic_id,
                                                        ctx->cntl.ErrorCode());
        GatewayConnRegistry::Instance().ClearDeadLogicRoute(ctx->conn_id, ctx->target_logic_id);
        const std::string err = BuildErrorFrame(
            ctx->request_payload, "logic server unavailable; please retry or re-enter map",
            gameproto::kErrLogicUnavailable);
        if (!err.empty())
            ctx->sink->SendFrame(err);
        return;
    }
    LogicFailoverGuard::Instance().ReportRpcSuccess(ctx->target_logic_id);
    if (!ctx->rsp.ok() || ctx->rsp.response_frame().empty()) {
        const std::string msg =
            ctx->rsp.message().empty()
                ? (ctx->rsp.error_code().empty() ? "dispatch_failed" : ctx->rsp.error_code())
                : ctx->rsp.message();
        const std::string err = BuildErrorFrame(ctx->request_payload, msg, ctx->rsp.error_code());
        if (!err.empty())
            ctx->sink->SendFrame(err);
        return;
    }
    ApplySnapshotRoute(ctx->sink, ctx->rsp.response_frame());
    ctx->sink->SendFrame(ctx->rsp.response_frame());
}

void OnGlobalServiceForwardDone(GlobalServiceForwardCallContext *ctx) {
    std::unique_ptr<GlobalServiceForwardCallContext> guard(ctx);
    ScopedLogTrace tr(ctx->trace_id.c_str(), ctx->req.meta().player_id());
    if (!ctx->sink)
        return;
    if (ctx->cntl.Failed()) {
        LOG_ERROR << "BrpcTransport GlobalServiceForward failed: " << ctx->cntl.ErrorText();
        const std::string err = BuildErrorFrame(ctx->request_payload, "globalservice unavailable",
                                                gameproto::kErrDependencyUnavailable);
        if (!err.empty())
            ctx->sink->SendFrame(err);
        return;
    }
    if (!ctx->rsp.ok() || ctx->rsp.response_frame().empty()) {
        const std::string msg = ctx->rsp.message().empty() ? "empty_response" : ctx->rsp.message();
        const std::string err = BuildErrorFrame(ctx->request_payload, msg);
        if (!err.empty())
            ctx->sink->SendFrame(err);
        return;
    }
    ctx->sink->SendFrame(ctx->rsp.response_frame());
}

void ApplyPlacementToHandle(const MapPlacementRecord &p, SessionHandle *handle) {
    handle->map_instance_id = p.map_instance_id;
    handle->owner_epoch = p.owner_epoch;
    handle->route_version = p.route_version;
    // 空 owner 不得覆盖 Login/Reconnect 已写入的 sticky（否则 Move 路径会刷 missing sticky）。
    if (!p.owner_gamelogic_id.empty())
        handle->gamelogic_instance_id = p.owner_gamelogic_id;
}

bool PlacementFromPb(const sess::PlacementRecord &pb, MapPlacementRecord *out) {
    if (!out || pb.map_instance_id() == 0)
        return false;
    if (pb.state() == "RECOVERING" || pb.state() == "CLOSED" || pb.state() == "FROZEN")
        return false;
    out->realm_id = pb.realm_id();
    out->map_template_id = pb.map_template_id();
    out->map_instance_id = pb.map_instance_id();
    out->owner_gamelogic_id = pb.owner_logic_server_id();
    out->owner_epoch = pb.owner_epoch();
    out->route_version = pb.route_version();
    out->frozen = (pb.state() == "FROZEN" || pb.state() == "MIGRATING");
    MapPlacement::Instance().UpsertCache(*out);
    return !out->owner_gamelogic_id.empty();
}

bool ResolvePlacementAuthority(uint32_t realm_id, uint64_t map_template_id,
                               uint64_t map_instance_id, MapPlacementRecord *out) {
    if (!out)
        return false;
    if (SessionRpcClient::Instance().ready()) {
        if (map_instance_id != 0) {
            sess::GetPlacementResponse grsp;
            if (!SessionRpcClient::Instance().GetPlacement(map_instance_id, &grsp))
                return false;
            return PlacementFromPb(grsp.placement(), out);
        }
        sess::ResolveOrCreateMapRequest req;
        req.set_realm_id(realm_id);
        req.set_map_template_id(map_template_id);
        req.set_map_instance_id(0);
        sess::ResolveOrCreateMapResponse rsp;
        if (!SessionRpcClient::Instance().ResolveOrCreateMap(req, &rsp))
            return false;
        return PlacementFromPb(rsp.placement(), out);
    }
    if (PlacementStore::Instance().Available()) {
        if (map_instance_id != 0) {
            PlacementRecord rec;
            if (!PlacementStore::Instance().Get(map_instance_id, &rec))
                return false;
            if (rec.state == PlacementState::Recovering || rec.state == PlacementState::Closed ||
                rec.state == PlacementState::Frozen)
                return false;
            out->realm_id = rec.realm_id;
            out->map_template_id = rec.map_template_id;
            out->map_instance_id = rec.map_instance_id;
            out->owner_gamelogic_id = rec.owner_logic_server_id;
            out->owner_epoch = rec.owner_epoch;
            out->route_version = rec.route_version;
            MapPlacement::Instance().UpsertCache(*out);
            return true;
        }
        ResolveOrCreateInput in;
        in.realm_id = realm_id;
        in.map_template_id = map_template_id;
        ResolveOrCreateResult result;
        if (!PlacementStore::Instance().ResolveOrCreate(in, &result) || !result.ok)
            return false;
        out->realm_id = result.placement.realm_id;
        out->map_template_id = result.placement.map_template_id;
        out->map_instance_id = result.placement.map_instance_id;
        out->owner_gamelogic_id = result.placement.owner_logic_server_id;
        out->owner_epoch = result.placement.owner_epoch;
        out->route_version = result.placement.route_version;
        MapPlacement::Instance().UpsertCache(*out);
        return true;
    }
    // Formal / require_lease：禁止本地随意 Claim
    if (FormalModeEnabled() || MapInstanceRegistry::Instance().require_lease())
        return false;
    // 开发回退：进程内缓存（非权威）
    return MapPlacement::Instance().ResolveOrAllocate(realm_id, map_template_id, map_instance_id,
                                                      out);
}

bool FillMapRouteFromRequest(const game::GameRequest &req, SessionHandle *handle,
                             MapPlacementRecord *placement) {
    if (!handle || !placement)
        return false;
    if (req.body_case() == game::GameRequest::kEnterMap) {
        const auto &e = req.enter_map();
        if (!ResolvePlacementAuthority(e.realm_id(), e.map_template_id(), e.map_instance_id(),
                                       placement))
            return false;
        ApplyPlacementToHandle(*placement, handle);
        return true;
    }
    uint64_t mid = 0;
    if (req.body_case() == game::GameRequest::kLeaveMap)
        mid = req.leave_map().map_instance_id();
    else if (req.body_case() == game::GameRequest::kMapPing)
        mid = req.map_ping().map_instance_id();
    else if (req.body_case() == game::GameRequest::kMove)
        mid = req.move().map_instance_id();
    if (mid == 0)
        return false;
    // 这条连接已经在该实例上：Move 直接用进图时写入的路由。
    // 每次同步 GetPlacement 会占住 Gateway 收包线程，心跳和别的连接的回包要等十几秒。
    // 路由过期由 Logic 的 epoch 拒绝，客户端再进图，不在这里刷新。
    if (req.body_case() == game::GameRequest::kMove && handle->map_instance_id == mid &&
        !handle->gamelogic_instance_id.empty() && handle->owner_epoch != 0) {
        placement->map_instance_id = mid;
        placement->owner_gamelogic_id = handle->gamelogic_instance_id;
        placement->owner_epoch = handle->owner_epoch;
        placement->route_version = handle->route_version;
        return true;
    }
    if (ResolvePlacementAuthority(0, 0, mid, placement)) {
        ApplyPlacementToHandle(*placement, handle);
        return true;
    }
    if (!MapPlacement::Instance().Get(mid, placement))
        return false;
    ApplyPlacementToHandle(*placement, handle);
    return true;
}

bool InitGlobalServiceChannel(std::unique_ptr<brpc::Channel> *out, const std::string &addr,
                              int timeout_ms) {
    if (!out || addr.empty())
        return false;
    auto ch = std::make_unique<brpc::Channel>();
    brpc::ChannelOptions opt;
    opt.protocol = "baidu_std";
    opt.timeout_ms = timeout_ms > 0 ? timeout_ms : 3000;
    opt.max_retry = 0;
    if (ch->Init(addr.c_str(), &opt) != 0) {
        LOG_ERROR << "BrpcTransport: World Channel::Init failed addr=" << addr;
        return false;
    }
    LOG_INFO << "BrpcTransport: world channel ready addr=" << addr;
    *out = std::move(ch);
    return true;
}

}  // namespace

BrpcTransport &BrpcTransport::Instance() {
    static BrpcTransport g;
    return g;
}

bool BrpcTransport::EnsureStarted(const std::vector<std::string> &logic_addrs, int timeout_ms) {
    return EnsureStarted(logic_addrs, {}, {}, timeout_ms);
}

bool BrpcTransport::EnsureStarted(const std::vector<std::string> &logic_addrs,
                                  const std::vector<std::string> &logic_instance_ids,
                                  int timeout_ms) {
    return EnsureStarted(logic_addrs, logic_instance_ids, {}, timeout_ms);
}

bool BrpcTransport::EnsureStarted(const std::vector<std::string> &logic_addrs,
                                  const std::vector<std::string> &logic_instance_ids,
                                  const std::vector<std::string> &globalservice_addrs,
                                  int timeout_ms) {
    if (!BrpcChannelManager::Instance().Init(logic_addrs, logic_instance_ids, timeout_ms))
        return false;
    MapPlacement::Instance().ConfigureOwners(BrpcChannelManager::Instance().instance_ids());
    globalservice_channel_.reset();
    if (!globalservice_addrs.empty()) {
        if (!InitGlobalServiceChannel(&globalservice_channel_, globalservice_addrs.front(),
                                      timeout_ms))
            return false;
    } else {
        LOG_WARN << "BrpcTransport: globalservice_addrs empty; mail/chat will fail on gateway role";
    }
    GameRequestTransport::Set(this);
    started_ = true;
    LOG_INFO << "BrpcTransport started (Dispatch path) logic=" << logic_addrs.size()
             << " globalservice=" << (globalservice_channel_ ? 1 : 0);
    return true;
}

void BrpcTransport::PostPlayerRequest(const SessionHandle &handle, std::string request_payload,
                                      std::shared_ptr<ReplySink> sink) {
    SessionHandle route = handle;
    MapPlacementRecord placement;
    game::GameRequest parsed;
    const bool parsed_ok = parsed.ParseFromString(request_payload);
    const bool to_globalservice = parsed_ok && gameproto::IsGlobalServiceRequest(parsed);

    // EnterMap 由 GatewayEnterMap 在 worker 编排；此处禁止 Placement 直改 sticky 后裸 Dispatch
    if (parsed_ok && !to_globalservice) {
        if (parsed.body_case() == game::GameRequest::kEnterMap ||
            parsed.body_case() == game::GameRequest::kSwitchLine ||
            parsed.body_case() == game::GameRequest::kEnqueueMap ||
            parsed.body_case() == game::GameRequest::kInteractPortal) {
            if (sink) {
                const std::string err =
                    BuildErrorFrame(request_payload, "enter_map_must_use_gateway_orchestrator");
                if (!err.empty())
                    sink->SendFrame(err);
            }
            return;
        }
        if (parsed.body_case() == game::GameRequest::kLeaveMap ||
            parsed.body_case() == game::GameRequest::kMapPing ||
            parsed.body_case() == game::GameRequest::kMove) {
            if (!FillMapRouteFromRequest(parsed, &route, &placement)) {
                if (sink) {
                    const std::string err =
                        BuildErrorFrame(request_payload, "map_placement_failed");
                    if (!err.empty())
                        sink->SendFrame(err);
                }
                return;
            }
            if (parsed.has_leave_map() && !placement.owner_gamelogic_id.empty())
                gateway::PreserveLeaveRouteVersion(handle, route);
        }
    }

    if (to_globalservice) {
        brpc::Channel *ch = globalservice_channel_.get();
        if (!ch) {
            if (sink) {
                const std::string err =
                    BuildErrorFrame(request_payload, "no_globalservice_channel");
                if (!err.empty())
                    sink->SendFrame(err);
            }
            return;
        }
        // bRPC 在回调结束时 delete 这个 ctx，不能交给 unique_ptr。
        auto *ctx = new GlobalServiceForwardCallContext();
        ctx->sink = std::move(sink);
        ctx->request_payload = request_payload;
        ctx->trace_id = luna::TraceContext::CurrentOrGenerate("gs");
        const std::string att = luna::TraceContext::EncodeAttachment(ctx->trace_id);
        if (!att.empty())
            ctx->cntl.request_attachment().append(att);
        ctx->req.mutable_meta()->set_player_id(route.player_id);
        ctx->req.mutable_meta()->set_connection_id(route.connection_id);
        ctx->req.mutable_meta()->set_generation(route.generation);
        ctx->req.set_request_payload(std::move(request_payload));
        fwd::GlobalServiceForward_Stub stub(ch);
        stub.Forward(&ctx->cntl, &ctx->req, &ctx->rsp,
                     brpc::NewCallback(&OnGlobalServiceForwardDone, ctx));
        return;
    }

    // 正式业务：异步 Dispatch（不再走 GameLogicForward）
    const bool is_register = parsed_ok && parsed.body_case() == game::GameRequest::kRegister;
    if (route.gamelogic_instance_id.empty() && !is_register) {
        // 二次兜底：连接 registry 上的 sticky（Login 已绑、Placement owner 为空时）。
        GatewayConnRegistry::Bind sticky;
        if (route.connection_id != 0 &&
            GatewayConnRegistry::Instance().FindByConnection(route.connection_id, &sticky) &&
            !sticky.gamelogic_instance_id.empty()) {
            route.gamelogic_instance_id = sticky.gamelogic_instance_id;
            if (route.map_instance_id == 0)
                route.map_instance_id = sticky.map_instance_id;
            if (route.owner_epoch == 0)
                route.owner_epoch = sticky.map_owner_epoch;
            if (route.route_version == 0)
                route.route_version = sticky.route_version;
        }
    }
    if (route.gamelogic_instance_id.empty() && !is_register) {
        LOG_ERROR << "BrpcTransport: missing sticky gamelogic_instance_id player_id="
                  << route.player_id;
        if (sink) {
            const std::string err = BuildErrorFrame(request_payload, "unauthenticated_or_no_route");
            if (!err.empty())
                sink->SendFrame(err);
        }
        return;
    }

    if (!route.gamelogic_instance_id.empty() &&
        LogicFailoverGuard::Instance().IsQuarantined(route.gamelogic_instance_id)) {
        GatewayConnRegistry::Instance().ClearDeadLogicRoute(route.connection_id,
                                                            route.gamelogic_instance_id);
        if (sink) {
            const std::string err = BuildErrorFrame(
                request_payload, "logic server unavailable; please retry or re-enter map",
                gameproto::kErrLogicUnavailable);
            if (!err.empty())
                sink->SendFrame(err);
        }
        return;
    }

    std::shared_ptr<brpc::Channel> ch;
    if (!route.gamelogic_instance_id.empty())
        ch = BrpcChannelManager::Instance().SharedChannelForInstance(route.gamelogic_instance_id);
    if (!ch && is_register)
        ch = BrpcChannelManager::Instance().SharedChannelForPlayer(route.player_id);
    if (!ch) {
        LOG_ERROR << "BrpcTransport: unknown logic id fail-closed instance="
                  << route.gamelogic_instance_id << " player_id=" << route.player_id;
        if (sink) {
            const std::string err = BuildErrorFrame(request_payload, "unknown_logic_server_id",
                                                    gameproto::kErrLogicUnavailable);
            if (!err.empty())
                sink->SendFrame(err);
        }
        return;
    }

    // bRPC 在回调结束时 delete 这个 ctx，不能交给 unique_ptr。
    auto *ctx = new DispatchCallContext();
    ctx->channel_keep = ch;
    ctx->sink = std::move(sink);
    ctx->request_payload = request_payload;
    ctx->target_logic_id = route.gamelogic_instance_id;
    ctx->conn_id = route.connection_id;
    const uint64_t req_id = g_dispatch_req_id.fetch_add(1);
    ctx->req.set_request_id(req_id);
    ctx->req.set_player_id(route.player_id);
    ctx->req.set_session_id(route.session_id);
    ctx->req.set_fence_token(route.fence_token);
    ctx->req.set_gamelogic_instance_id(route.gamelogic_instance_id);
    ctx->req.set_map_instance_id(route.map_instance_id);
    ctx->req.set_map_owner_epoch(route.owner_epoch);
    ctx->req.set_route_version(route.route_version);
    ctx->req.set_generation(route.generation);
    ctx->req.set_client_seq(parsed_ok ? parsed.seq() : 0);
    if (parsed_ok && parsed.body_case() == game::GameRequest::kMove) {
        ctx->req.set_message_type("move");
    } else if (parsed_ok) {
        std::ostringstream os;
        os << "body_" << static_cast<int>(parsed.body_case());
        ctx->req.set_message_type(os.str());
    }
    ctx->trace_id = luna::TraceContext::CurrentOrGenerate("gw");
    ctx->req.set_trace_id(ctx->trace_id);
    ctx->req.set_trace_context(ctx->trace_id);
    ctx->req.set_deadline_ms(3000);
    ctx->req.set_payload(std::move(request_payload));
    ctx->cntl.set_timeout_ms(3000);

    glrpc::GameLogicService_Stub stub(ch.get());
    stub.Dispatch(&ctx->cntl, &ctx->req, &ctx->rsp, brpc::NewCallback(&OnDispatchDone, ctx));
}
