/**
 * @file GameLogicServiceImpl.cpp
 * @brief 共享玩家绑定状态、节点与会话校验，以及定向推送所需的绑定查询。
 */
#include "GameLogicServiceImpl.h"
#include "GameLogicServiceInternal.h"

#include "AoiRecipientGate.h"
#include "GameLogic.h"
#include "Logging.h"
#include "MapInstanceRegistry.h"
#include "MapRuntime.h"
#include "PlacementStore.h"
#include "PlayerSerialQueue.h"
#include "TraceContext.h"
#include "game.pb.h"

#include <brpc/controller.h>
#include <vector>

namespace game_logic_service_internal {

std::mutex g_bound_mu;
std::unordered_map<uint64_t, BoundPlayer> g_bound;

bool LocalLogicOk(const std::string &req_logic, std::string *err) {
    if (req_logic.empty())
        return true;  // 兼容旧客户端未填
    const std::string &local = MapInstanceRegistry::Instance().local_instance_id();
    if (req_logic == local)
        return true;
    if (err)
        *err = "wrong gamelogic owner want=" + local + " got=" + req_logic;
    return false;
}

bool FenceOk(uint64_t player_id, const std::string &session_id, const std::string &fence,
             uint64_t generation, std::string *err) {
    std::lock_guard<std::mutex> lk(g_bound_mu);
    auto it = g_bound.find(player_id);
    if (it == g_bound.end()) {
        if (err)
            *err = "player not bound";
        return false;
    }
    if (!session_id.empty() && it->second.session_id != session_id) {
        if (err)
            *err = "session_id mismatch";
        return false;
    }
    if (it->second.fence_token != fence) {
        if (err)
            *err = "fence_token rejected";
        return false;
    }
    if (generation != 0 && it->second.generation != 0 && generation != it->second.generation) {
        if (err)
            *err = "generation rejected";
        return false;
    }
    return true;
}

}  // namespace game_logic_service_internal

using game_logic_service_internal::BoundPlayer;
using game_logic_service_internal::LocalLogicOk;
using game_logic_service_internal::g_bound;
using game_logic_service_internal::g_bound_mu;

namespace {

bool GetPushTargetLocked(uint64_t player_id, std::string *gateway_instance_id,
                         std::string *session_id) {
    auto it = g_bound.find(player_id);
    if (it == g_bound.end())
        return false;
    if (gateway_instance_id)
        *gateway_instance_id = it->second.gateway_instance_id;
    if (session_id)
        *session_id = it->second.session_id;
    return !it->second.gateway_instance_id.empty() && !it->second.session_id.empty();
}

}  // namespace

bool GameLogicGetPushTarget(uint64_t player_id, std::string *gateway_instance_id,
                            std::string *session_id) {
    std::lock_guard<std::mutex> lk(g_bound_mu);
    return GetPushTargetLocked(player_id, gateway_instance_id, session_id);
}

bool GameLogicGetBoundMeta(uint64_t player_id, std::string *gateway_instance_id,
                           std::string *session_id, std::string *fence_token,
                           uint64_t *generation) {
    std::lock_guard<std::mutex> lk(g_bound_mu);
    auto it = g_bound.find(player_id);
    if (it == g_bound.end())
        return false;
    if (gateway_instance_id)
        *gateway_instance_id = it->second.gateway_instance_id;
    if (session_id)
        *session_id = it->second.session_id;
    if (fence_token)
        *fence_token = it->second.fence_token;
    if (generation)
        *generation = it->second.generation;
    return true;
}

void GameLogicServiceImpl::BindPlayer(::google::protobuf::RpcController *controller,
                                      const ::glrpc::BindPlayerRequest *request,
                                      ::glrpc::BindPlayerResponse *response,
                                      ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->player_id() == 0 || request->fence_token().empty()) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        response->set_message("player_id/fence_token required");
        return;
    }
    std::string err;
    if (!LocalLogicOk(request->gamelogic_instance_id(), &err)) {
        response->set_ok(false);
        response->set_error_code("ERR_WRONG_GAMELOGIC_OWNER");
        response->set_message(err);
        return;
    }
    const uint64_t player_id = request->player_id();
    BoundPlayer bp;
    bp.session_id = request->session_id();
    bp.fence_token = request->fence_token();
    bp.gateway_instance_id = request->gateway_instance_id();
    bp.map_instance_id = request->map_instance_id();
    bp.map_owner_epoch = request->map_owner_epoch();
    bp.route_version = request->route_version();
    bp.generation = request->generation();
    bp.transfer_id = request->transfer_id();
    bp.frozen = false;
    bp.last_client_seq = 0;
    bool idempotent_bind = false;
    {
        std::lock_guard<std::mutex> lk(g_bound_mu);
        auto it = g_bound.find(player_id);
        if (it != g_bound.end() && bp.generation != 0 && it->second.generation != 0 &&
            bp.generation < it->second.generation) {
            response->set_ok(false);
            response->set_error_code("STALE_GENERATION");
            response->set_message("stale bind generation");
            return;
        }
        if (it != g_bound.end() && !bp.transfer_id.empty() &&
            it->second.transfer_id == bp.transfer_id && !it->second.frozen) {
            // 同一 transfer 重登：刷新 session/fence，否则随后 Dispatch 报 session_id mismatch。
            it->second.session_id = bp.session_id;
            it->second.fence_token = bp.fence_token;
            it->second.generation = bp.generation;
            it->second.gateway_instance_id = bp.gateway_instance_id;
            if (bp.map_instance_id != 0)
                it->second.map_instance_id = bp.map_instance_id;
            response->set_ok(true);
            response->set_message("prepare idempotent");
            response->set_bag_item_kinds(0);
            game::PlayerAttributes attrs;
            if (GameLogic::Instance().GetPlayerAttributes(player_id, &attrs)) {
                std::string pb;
                if (attrs.SerializeToString(&pb))
                    response->set_profile_pb(pb);
            }
            idempotent_bind = true;
        } else {
            // 新 fence/session：重置 client_seq
            g_bound[player_id] = bp;
        }
    }
    if (idempotent_bind) {
        AoiRecipientGate::Instance().Clear(player_id);
        // 只刷新 session 就返回会让实体一直 connected=false：分线人数还在，视野快照是空的。
        AoiPushBatch pushes;
        MapEntity self;
        std::vector<MapEntity> snap;
        bool on_map = MapRuntime::Instance().Reconnect(player_id, bp.gateway_instance_id,
                                                       bp.session_id, &self, &snap, &pushes);
        if (on_map)
            GameLogic::Instance().EmitAoi(pushes);
        if (!on_map && bp.map_instance_id != 0 &&
            MapRuntime::Instance().HasPlayer(bp.map_instance_id, player_id))
            on_map = true;
        response->set_on_map(on_map);
        response->set_map_instance_id(bp.map_instance_id);
        return;
    }
    done_guard.release();
    auto *rsp = response;
    auto *closure = done;
    const auto req_copy = *request;
    if (!PlayerSerialQueue::Instance().TryPost(player_id, [player_id, req_copy, rsp, closure]() {
            luna::ScopedTrace tr(req_copy.trace_context(), "gl", player_id);
            brpc::ClosureGuard g(closure);
            std::string load_err;
            game::PlayerAttributes attrs;
            if (!GameLogic::Instance().BindAuthenticatedPlayer(player_id, &load_err, &attrs)) {
                {
                    std::lock_guard<std::mutex> lk(g_bound_mu);
                    g_bound.erase(player_id);
                }
                rsp->set_ok(false);
                rsp->set_error_code("ERR_PLAYER_LOAD_FAILED");
                rsp->set_message(load_err.empty() ? "player load failed" : load_err);
                return;
            }
            rsp->set_ok(true);
            rsp->set_message("player ready");
            rsp->set_bag_item_kinds(0);
            AoiRecipientGate::Instance().Clear(player_id);
            {
                std::string pb;
                if (attrs.SerializeToString(&pb))
                    rsp->set_profile_pb(pb);
            }
            AoiPushBatch pushes;
            MapEntity self;
            std::vector<MapEntity> snap;
            bool on_map =
                MapRuntime::Instance().Reconnect(player_id, req_copy.gateway_instance_id(),
                                                 req_copy.session_id(), &self, &snap, &pushes);
            if (on_map)
                GameLogic::Instance().EmitAoi(pushes);
            if (!on_map && req_copy.map_instance_id() != 0 &&
                MapRuntime::Instance().HasPlayer(req_copy.map_instance_id(), player_id))
                on_map = true;
            rsp->set_on_map(on_map);
            rsp->set_map_instance_id(req_copy.map_instance_id());
            // 仅在真正回到地图时 Resume；on_map=false 时保持 parked，避免幽灵占 softcap。
            if (on_map && req_copy.map_instance_id() != 0)
                PlacementStore::Instance().ResumeParked(player_id);
            LOG_INFO << "BindPlayer ok player_id=" << player_id
                     << " session=" << req_copy.session_id() << " gen=" << req_copy.generation()
                     << " gw=" << req_copy.gateway_instance_id() << " on_map=" << on_map;
        })) {
        brpc::ClosureGuard g(closure);
        {
            std::lock_guard<std::mutex> lk(g_bound_mu);
            g_bound.erase(player_id);
        }
        rsp->set_ok(false);
        rsp->set_error_code("ERR_OVERLOAD");
        rsp->set_message("player serial queue full");
    }
}

void GameLogicServiceImpl::UnbindPlayer(::google::protobuf::RpcController *controller,
                                        const ::glrpc::UnbindPlayerRequest *request,
                                        ::glrpc::UnbindPlayerResponse *response,
                                        ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request) {
        response->set_ok(false);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_bound_mu);
        auto it = g_bound.find(request->player_id());
        if (it != g_bound.end()) {
            if (!request->session_id().empty() && it->second.session_id != request->session_id()) {
                response->set_ok(true);
                response->set_message("stale unbind skipped (session replaced)");
                return;
            }
            if (!request->fence_token().empty() &&
                it->second.fence_token != request->fence_token()) {
                response->set_ok(true);
                response->set_message("stale unbind skipped (fence replaced)");
                return;
            }
        }
        // 未绑定：幂等成功，仍走 LeaveAll 清残留 AOI。
    }
    GameLogic::Instance().InvalidateSessionTokenCache(request->player_id());
    // 串行队列上收尾，避免与在途 Dispatch 竞态
    const uint64_t pid = request->player_id();
    const std::string reason = request->reason().empty() ? "unbind" : request->reason();
    const std::string expect_sid = request->session_id();
    const std::string expect_fence = request->fence_token();
    const uint64_t expect_gen = request->generation();
    done_guard.release();
    auto *rsp = response;
    auto *closure = done;
    const bool urgent_unbind = reason == "tcp_disconnect" || reason == "transfer_finalize";
    if (!PlayerSerialQueue::Instance().TryPost(
            pid,
            [pid, reason, expect_sid, expect_fence, expect_gen, rsp, closure]() {
                brpc::ClosureGuard g(closure);
                {
                    std::lock_guard<std::mutex> lk(g_bound_mu);
                    auto it = g_bound.find(pid);
                    if (it != g_bound.end()) {
                        // 重连已写入新 fence/generation：旧 TCP 的迟到 Unbind 必须跳过，
                        // 否则会在 Reconnect 成功后再次 Disconnect，客户端表现为 reconnect failed。
                        if (!expect_sid.empty() && it->second.session_id != expect_sid) {
                            rsp->set_ok(true);
                            rsp->set_message("stale unbind skipped (session replaced)");
                            return;
                        }
                        if (!expect_fence.empty() && it->second.fence_token != expect_fence) {
                            rsp->set_ok(true);
                            rsp->set_message("stale unbind skipped (fence replaced)");
                            return;
                        }
                        if (expect_gen != 0 && it->second.generation != 0 &&
                            expect_gen < it->second.generation) {
                            rsp->set_ok(true);
                            rsp->set_message("stale unbind skipped (generation)");
                            return;
                        }
                        g_bound.erase(it);
                    }
                }
                AoiPushBatch pushes;
                if (reason == "tcp_disconnect") {
                    MapRuntime::Instance().Disconnect(pid, &pushes);
                } else if (reason == "transfer_finalize") {
                    MapRuntime::Instance().LeaveAll(pid, &pushes);
                    MapInstanceRegistry::Instance().RemovePlayerFromAll(pid);
                } else {
                    MapRuntime::Instance().LeaveAll(pid, &pushes);
                    MapInstanceRegistry::Instance().RemovePlayerFromAll(pid);
                    PlacementStore::Instance().ReleaseByPlayer(pid);
                }
                GameLogic::Instance().EmitAoi(pushes);
                GameLogic::Instance().FlushLastSafe(pid, reason.c_str());
                GameLogic::Instance().FlushBag(pid, reason);
                rsp->set_ok(true);
                rsp->set_message("unbound");
            },
            urgent_unbind)) {
        brpc::ClosureGuard g(closure);
        rsp->set_ok(false);
        rsp->set_message("ERR_OVERLOAD: player serial queue full; unbind not applied");
    }
}
