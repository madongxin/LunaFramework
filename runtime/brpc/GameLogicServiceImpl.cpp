/**
 * @file GameLogicServiceImpl.cpp
 * @brief GameLogicServiceImpl 实现
 */
#include "GameLogicServiceImpl.h"

#include "AoiEvidence.h"
#include "AoiRecipientGate.h"
#include "ClientSeqGate.h"
#include "FormalMode.h"
#include "ForwardMetaContext.h"
#include "GameLogic.h"
#include "GameService.h"
#include "Logging.h"
#include "OpsMetrics.h"
#include "ServerStats.h"
#include "MapInstanceRegistry.h"
#include "MapRuntime.h"
#include "MailService.h"
#include "PlayerSerialQueue.h"
#include "game.pb.h"

#include "PlacementStore.h"

#include <brpc/controller.h>
#include <bthread/countdown_event.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace {

std::string FnvChecksum(const std::string &raw) {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : raw) {
        h ^= c;
        h *= 1099511628211ull;
    }
    char buf[20];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

std::string ChecksumRuntimeState(const glrpc::PlayerRuntimeState &st) {
    std::string raw;
    st.SerializeToString(&raw);
    return FnvChecksum(raw);
}

struct BoundPlayer {
    std::string session_id;
    std::string fence_token;
    std::string gateway_instance_id;
    uint64_t map_instance_id = 0;
    uint64_t map_owner_epoch = 0;
    uint64_t route_version = 0;
    uint64_t generation = 0;
    uint64_t last_client_seq = 0;
    std::string last_response_frame;
    bool frozen = false;
    std::string transfer_id;
    std::string last_import_checksum;
};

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

/** client_seq：0=不检查；==last 幂等；>last 前进（允许 Gateway 本地消息造成的空洞）；<last 拒绝 */
using SeqDecision = ClientSeqDecision;

SeqDecision CheckClientSeq(uint64_t player_id, uint64_t client_seq, std::string *cached_frame,
                           std::string *err) {
    std::lock_guard<std::mutex> lk(g_bound_mu);
    auto it = g_bound.find(player_id);
    if (client_seq != 0 && it == g_bound.end()) {
        if (err)
            *err = "player not bound";
        return SeqDecision::Reject;
    }
    const uint64_t last = (it == g_bound.end()) ? 0 : it->second.last_client_seq;
    const std::string &cached =
        (it == g_bound.end()) ? std::string() : it->second.last_response_frame;
    const SeqDecision d = EvaluateClientSeq(last, client_seq, cached, cached_frame, err);
    if (d == SeqDecision::Reject) {
        const uint64_t expected_seq_min = last == 0 ? 1 : last;
        ServerStats::move_err_stale_seq.fetch_add(1, std::memory_order_relaxed);
        SetLogPlayer(player_id);
        SetLogErrorCode("ERR_STALE_SEQ");
        LOG_WARN << "ERR_STALE_SEQ expected_seq_min=" << expected_seq_min
                 << " received_seq=" << client_seq << " player_id=" << player_id;
        SetLogErrorCode("");
    }
    return d;
}

void ResetClientSeqWindow(uint64_t player_id) {
    std::lock_guard<std::mutex> lk(g_bound_mu);
    auto it = g_bound.find(player_id);
    if (it == g_bound.end())
        return;
    it->second.last_client_seq = 0;
    it->second.last_response_frame.clear();
}

void CommitClientSeq(uint64_t player_id, uint64_t client_seq, const std::string &frame) {
    if (client_seq == 0)
        return;
    std::lock_guard<std::mutex> lk(g_bound_mu);
    auto it = g_bound.find(player_id);
    if (it == g_bound.end())
        return;
    it->second.last_client_seq = client_seq;
    it->second.last_response_frame = frame;
}

void ExecuteDispatch(const glrpc::ClientCommand &request, glrpc::CommandResult *response) {
    response->Clear();
    std::string err;
    if (!LocalLogicOk(request.gamelogic_instance_id(), &err)) {
        response->set_ok(false);
        response->set_error_code("ERR_WRONG_GAMELOGIC_OWNER");
        response->set_message(err);
        return;
    }
    if (!FenceOk(request.player_id(), request.session_id(), request.fence_token(),
                 request.generation(), &err)) {
        response->set_ok(false);
        response->set_error_code("FENCE_REJECT");
        response->set_message(err);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_bound_mu);
        auto it = g_bound.find(request.player_id());
        if (it != g_bound.end()) {
            if (it->second.frozen) {
                response->set_ok(false);
                response->set_error_code("PLAYER_FROZEN");
                response->set_message("player frozen for transfer");
                return;
            }
            const bool is_enter_map = request.message_type() == "enter_map";
            if (!is_enter_map && request.route_version() != 0 && it->second.route_version != 0 &&
                request.route_version() < it->second.route_version) {
                response->set_ok(false);
                response->set_error_code("ERR_ROUTE_STALE");
                response->set_message("route_version stale");
                return;
            }
        }
    }

    std::string cached;
    const SeqDecision sd = CheckClientSeq(request.player_id(), request.client_seq(), &cached, &err);
    if (sd == SeqDecision::Reject) {
        response->set_ok(false);
        response->set_error_code("ERR_STALE_SEQ");
        response->set_message(err.empty() ? "client_seq out of order" : err);
        return;
    }
    if (sd == SeqDecision::Idempotent) {
        response->set_ok(true);
        response->set_message("idempotent");
        if (!cached.empty())
            response->set_response_frame(cached);
        return;
    }

    if (request.map_instance_id() != 0) {
        const MapWriteFence fence = MapInstanceRegistry::Instance().CheckWrite(
            request.map_instance_id(), request.map_owner_epoch());
        // Formal 禁止隐式 Claim，但仍须放行 enter_map：由 HandleEnterMap 校验权威 Placement 后再 Claim。
        // 本地 lease 过期/缺失时同样放行 enter_map（先 Release 再让 HandleEnterMap 按权威记录 Claim）。
        // 非 Formal 保留空 message_type 兼容旧客户端。
        const bool is_enter_map = request.message_type() == "enter_map" ||
                                  (!FormalModeEnabled() && request.message_type().empty());
        const bool allow_enter_reclaim = is_enter_map && (fence == MapWriteFence::NotClaimed ||
                                                          fence == MapWriteFence::LeaseExpired ||
                                                          fence == MapWriteFence::LeaseMissing);
        if (allow_enter_reclaim &&
            (fence == MapWriteFence::LeaseExpired || fence == MapWriteFence::LeaseMissing)) {
            MapInstanceRegistry::Instance().Release(request.map_instance_id());
        }
        if (fence != MapWriteFence::Ok && !allow_enter_reclaim) {
            response->set_ok(false);
            if (fence == MapWriteFence::LeaseExpired) {
                response->set_error_code("LEASE_EXPIRED");
                response->set_message("map owner lease expired");
                MapInstanceRegistry::Instance().Release(request.map_instance_id());
            } else if (fence == MapWriteFence::LeaseMissing) {
                response->set_error_code("LEASE_MISSING");
                response->set_message("map lease missing or zero");
            } else if (fence == MapWriteFence::NotClaimed) {
                response->set_error_code("NOT_CLAIMED");
                response->set_message("map not claimed on this logic");
            } else {
                response->set_error_code("STALE_EPOCH");
                response->set_message("stale map_owner_epoch");
            }
            return;
        }
    }

    ForwardRouteMeta meta;
    meta.player_id = request.player_id();
    meta.map_instance_id = request.map_instance_id();
    meta.owner_epoch = request.map_owner_epoch();
    meta.route_version = request.route_version();
    meta.client_seq = request.client_seq();
    meta.gamelogic_instance_id = request.gamelogic_instance_id();
    meta.session_id = request.session_id();
    meta.fence_token = request.fence_token();
    meta.generation = request.generation();
    std::string out_frame;
    bool ok = false;
    const uint64_t map_key = request.map_instance_id();
    if (map_key != 0 && PlayerSerialQueue::MapMailbox().started()) {
        // 同一条线的 Move 堆在邮箱里时，继续排只会在客户端丢掉序号之后才回。
        // 立刻 ERR_OVERLOADED，序号还对得上，客户端可以发下一条。
        constexpr size_t kMoveQueueReject = 8;
        if (request.message_type() == "move" &&
            PlayerSerialQueue::MapMailbox().QueuedOnShard(map_key) >= kMoveQueueReject) {
            response->set_ok(false);
            response->set_error_code("ERR_OVERLOADED");
            response->set_message("map mailbox overloaded");
            IOpsMetrics &ops_3 = OpsMetrics::Instance();
            ops_3.IncMoveOverloaded();
            return;
        }
        // std::condition_variable 会占死 brpc 的 pthread，后面的 Move 都进不来。
        // 只把信号放在任务对象里：任务跑完或被丢掉时才 signal，等待方让出 worker。
        auto ev = std::make_shared<bthread::CountdownEvent>();
        std::atomic<bool> ran{false};
        std::function<void()> task =
            [&, ev, guard = std::shared_ptr<void>(nullptr, [ev](void *) { ev->signal(); })]() {
                ForwardMetaContext::Set(meta);
                ok = gameproto::HandleFrame(request.payload(), &out_frame);
                ForwardMetaContext::Clear();
                ran.store(true, std::memory_order_release);
            };
        if (!PlayerSerialQueue::MapMailbox().TryPost(map_key, std::move(task))) {
            response->set_ok(false);
            response->set_error_code("ERR_OVERLOADED");
            response->set_message("map mailbox overloaded");
                IOpsMetrics &ops_2 = OpsMetrics::Instance();
            if (request.message_type() == "move")
                ops_2.IncMoveOverloaded();
            return;
        }
        ev->wait();
        if (!ran.load(std::memory_order_acquire)) {
            response->set_ok(false);
            response->set_error_code("ERR_OVERLOADED");
            response->set_message("map mailbox dropped");
                IOpsMetrics &ops_1 = OpsMetrics::Instance();
            if (request.message_type() == "move")
                ops_1.IncMoveOverloaded();
            return;
        }
    } else {
        ForwardMetaContext::Set(meta);
        ok = gameproto::HandleFrame(request.payload(), &out_frame);
        ForwardMetaContext::Clear();
    }
    response->set_ok(ok);
    response->set_message(ok ? "ok" : "handle_frame_failed");
    if (!out_frame.empty())
        response->set_response_frame(out_frame);
    if (!ok)
        return;
    if (request.message_type() == "enter_map") {
        // EnterMap 确认后重新开序号窗口，避免登录阶段或上一局的 seq 把首个 Move 判成过期。
        ResetClientSeqWindow(request.player_id());
        IMapRuntime &map_runtime_9 = MapRuntime::Instance();
        map_runtime_9.ResetClientSeq(request.player_id());
        return;
    }
    CommitClientSeq(request.player_id(), request.client_seq(), out_frame);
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
            IGameLogic &game_logic_14 = GameLogic::Instance();
            if (game_logic_14.GetPlayerAttributes(player_id, &attrs)) {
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
        IMapRuntime &map_runtime_8 = MapRuntime::Instance();
        bool on_map = map_runtime_8.Reconnect(player_id, bp.gateway_instance_id,
                                                       bp.session_id, &self, &snap, &pushes);
            IGameLogic &game_logic_13 = GameLogic::Instance();
        if (on_map)
            game_logic_13.EmitAoi(pushes);
            IMapRuntime &map_runtime_7 = MapRuntime::Instance();
        if (!on_map && bp.map_instance_id != 0 &&
            map_runtime_7.HasPlayer(bp.map_instance_id, player_id))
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
            IGameLogic &game_logic_12 = GameLogic::Instance();
            IMapRuntime &map_runtime_6 = MapRuntime::Instance();
            IGameLogic &game_logic_11 = GameLogic::Instance();
            IMapRuntime &map_runtime_5 = MapRuntime::Instance();
            IPlacementStore &placement_2 = PlacementStore::Instance();
            brpc::ClosureGuard g(closure);
            std::string load_err;
            game::PlayerAttributes attrs;
            if (!game_logic_12.BindAuthenticatedPlayer(player_id, &load_err, &attrs)) {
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
                map_runtime_6.Reconnect(player_id, req_copy.gateway_instance_id(),
                                                 req_copy.session_id(), &self, &snap, &pushes);
            if (on_map)
                game_logic_11.EmitAoi(pushes);
            if (!on_map && req_copy.map_instance_id() != 0 &&
                map_runtime_5.HasPlayer(req_copy.map_instance_id(), player_id))
                on_map = true;
            rsp->set_on_map(on_map);
            rsp->set_map_instance_id(req_copy.map_instance_id());
            // 仅在真正回到地图时 Resume；on_map=false 时保持 parked，避免幽灵占 softcap。
            if (on_map && req_copy.map_instance_id() != 0)
                placement_2.ResumeParked(player_id);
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

void GameLogicServiceImpl::Dispatch(::google::protobuf::RpcController *controller,
                                    const ::glrpc::ClientCommand *request,
                                    ::glrpc::CommandResult *response,
                                    ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->player_id() == 0) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        response->set_message("player_id required");
        return;
    }

    // 快速路径校验（仍在 brpc 线程，避免无意义入队）
    std::string err;
    if (!LocalLogicOk(request->gamelogic_instance_id(), &err)) {
        response->set_ok(false);
        response->set_error_code("ERR_WRONG_GAMELOGIC_OWNER");
        response->set_message(err);
        return;
    }
    if (!FenceOk(request->player_id(), request->session_id(), request->fence_token(),
                 request->generation(), &err)) {
        response->set_ok(false);
        response->set_error_code("FENCE_REJECT");
        response->set_message(err);
        return;
    }

    // 异步：释放 ClosureGuard，由串行队列线程完成 done
    auto cmd = std::make_shared<glrpc::ClientCommand>(*request);
    auto *rsp = response;
    auto *closure = done;
    done_guard.release();
    const uint64_t pid = cmd->player_id();
    const auto queued_at = std::chrono::steady_clock::now();
    const bool posted =
        PlayerSerialQueue::Instance().TryPost(pid, [cmd, rsp, closure, queued_at]() {
            const auto queued_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                       std::chrono::steady_clock::now() - queued_at)
                                       .count();
            // MailClaim：真异步 GameDB，不阻塞同 shard 其他玩家
            game::GameRequest greq;
            const bool parsed = greq.ParseFromString(cmd->payload());
            if (parsed && greq.has_move())
                AoiNoteMoveStage(AoiMoveStage::SerialQueue, queued_us, false, false);
            if (parsed && (greq.has_mail_claim() || greq.has_mail_batch_claim())) {
                std::string err;
                if (!LocalLogicOk(cmd->gamelogic_instance_id(), &err) ||
                    !FenceOk(cmd->player_id(), cmd->session_id(), cmd->fence_token(),
                             cmd->generation(), &err)) {
                    brpc::ClosureGuard g(closure);
                    rsp->Clear();
                    rsp->set_ok(false);
                    rsp->set_error_code("FENCE_REJECT");
                    rsp->set_message(err);
                    return;
                }
                PlayerSerialQueue::Instance().MarkAsyncInFlight(cmd->player_id());
                game::GameResponse placeholder;
                auto on_done = [cmd, rsp, closure](game::GameResponse gr) {
                    brpc::ClosureGuard g(closure);
                    std::string out_frame;
                    gr.SerializeToString(&out_frame);
                    rsp->Clear();
                    rsp->set_ok(gr.ok());
                    rsp->set_message(gr.message());
                    if (!out_frame.empty())
                        rsp->set_response_frame(out_frame);
                    if (gr.ok())
                        CommitClientSeq(cmd->player_id(), cmd->client_seq(), out_frame);
                };
                bool started = false;
                if (greq.has_mail_claim()) {
                    started = MailService::Instance().BeginHandleMailClaimAsync(
                        greq.mail_claim(), &placeholder, on_done);
                } else {
                    started = MailService::Instance().BeginHandleMailBatchClaimAsync(
                        greq.mail_batch_claim(), &placeholder, on_done);
                }
                if (!started) {
                    PlayerSerialQueue::Instance().ClearAsyncInFlight(cmd->player_id());
                    brpc::ClosureGuard g(closure);
                    std::string out_frame;
                    placeholder.SerializeToString(&out_frame);
                    rsp->Clear();
                    rsp->set_ok(placeholder.ok());
                    rsp->set_message(placeholder.message());
                    if (!out_frame.empty())
                        rsp->set_response_frame(out_frame);
                }
                return;
            }
            brpc::ClosureGuard g(closure);
            ExecuteDispatch(*cmd, rsp);
        });
    if (!posted) {
        brpc::ClosureGuard g(closure);
        rsp->Clear();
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
    IGameLogic &game_logic_10 = GameLogic::Instance();
    game_logic_10.InvalidateSessionTokenCache(request->player_id());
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
                IMapRuntime &map_runtime_4 = MapRuntime::Instance();
                IMapRuntime &map_runtime_3 = MapRuntime::Instance();
                IMapRuntime &map_runtime_2 = MapRuntime::Instance();
                IPlacementStore &placement_1 = PlacementStore::Instance();
                IGameLogic &game_logic_9 = GameLogic::Instance();
                IGameLogic &game_logic_8 = GameLogic::Instance();
                IGameLogic &game_logic_7 = GameLogic::Instance();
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
                    map_runtime_4.Disconnect(pid, &pushes);
                } else if (reason == "transfer_finalize") {
                    map_runtime_3.LeaveAll(pid, &pushes);
                    MapInstanceRegistry::Instance().RemovePlayerFromAll(pid);
                } else {
                    map_runtime_2.LeaveAll(pid, &pushes);
                    MapInstanceRegistry::Instance().RemovePlayerFromAll(pid);
                    placement_1.ReleaseByPlayer(pid);
                }
                game_logic_9.EmitAoi(pushes);
                game_logic_8.FlushLastSafe(pid, reason.c_str());
                game_logic_7.FlushBag(pid, reason);
                rsp->set_ok(true);
                rsp->set_message("unbound");
            },
            urgent_unbind)) {
        brpc::ClosureGuard g(closure);
        rsp->set_ok(false);
        rsp->set_message("ERR_OVERLOAD: player serial queue full; unbind not applied");
    }
}

void GameLogicServiceImpl::FreezePlayer(::google::protobuf::RpcController *controller,
                                        const ::glrpc::FreezePlayerRequest *request,
                                        ::glrpc::FreezePlayerResponse *response,
                                        ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->player_id() == 0) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        return;
    }
    std::string err;
    if (!FenceOk(request->player_id(), request->session_id(), request->fence_token(), 0, &err)) {
        response->set_ok(false);
        response->set_error_code("FENCE_REJECT");
        response->set_message(err);
        return;
    }
    // 串行队列屏障：入队后排在冻结前 Dispatch 之后执行，再拒绝新写
    const uint64_t pid = request->player_id();
    const std::string transfer_id = request->transfer_id();
    done_guard.release();
    auto *rsp = response;
    auto *closure = done;
    if (!PlayerSerialQueue::Instance().TryPost(pid, [pid, transfer_id, rsp, closure]() {
            IGameLogic &game_logic_6 = GameLogic::Instance();
            brpc::ClosureGuard g(closure);
            std::lock_guard<std::mutex> lk(g_bound_mu);
            auto it = g_bound.find(pid);
            if (it == g_bound.end()) {
                rsp->set_ok(false);
                rsp->set_error_code("NOT_BOUND");
                rsp->set_message("player not bound");
                return;
            }
            if (it->second.frozen &&
                (transfer_id.empty() || it->second.transfer_id == transfer_id)) {
                rsp->set_ok(true);
                rsp->set_message("already frozen");
                return;
            }
            it->second.frozen = true;
            if (!transfer_id.empty())
                it->second.transfer_id = transfer_id;
            game_logic_6.SetAoiHold(pid, true);
            rsp->set_ok(true);
            rsp->set_message("frozen");
            LOG_INFO << "FreezePlayer ok player_id=" << pid << " transfer=" << transfer_id;
        })) {
        brpc::ClosureGuard g(closure);
        rsp->set_ok(false);
        rsp->set_error_code("ERR_OVERLOAD");
        rsp->set_message("player serial queue full");
    }
}

void GameLogicServiceImpl::ExportPlayerSnapshot(::google::protobuf::RpcController *controller,
                                                const ::glrpc::ExportPlayerSnapshotRequest *request,
                                                ::glrpc::ExportPlayerSnapshotResponse *response,
                                                ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->player_id() == 0) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        return;
    }
    std::string err;
    if (!FenceOk(request->player_id(), request->session_id(), request->fence_token(), 0, &err)) {
        response->set_ok(false);
        response->set_error_code("FENCE_REJECT");
        response->set_message(err);
        return;
    }
    const auto req_copy = *request;
    const uint64_t pid = request->player_id();
    done_guard.release();
    auto *rsp = response;
    auto *closure = done;
    if (!PlayerSerialQueue::Instance().TryPost(pid, [req_copy, rsp, closure]() {
            IGameLogic &game_logic_5 = GameLogic::Instance();
            IGameLogic &game_logic_4 = GameLogic::Instance();
            brpc::ClosureGuard g(closure);
            BoundPlayer bp;
            {
                std::lock_guard<std::mutex> lk(g_bound_mu);
                auto it = g_bound.find(req_copy.player_id());
                if (it == g_bound.end()) {
                    rsp->set_ok(false);
                    rsp->set_error_code("NOT_BOUND");
                    rsp->set_message("player not bound");
                    return;
                }
                const bool reconnect_snap =
                    req_copy.transfer_id().find("reconnect") != std::string::npos;
                if (!it->second.frozen && !reconnect_snap) {
                    rsp->set_ok(false);
                    rsp->set_error_code("NOT_FROZEN");
                    rsp->set_message("export requires freeze");
                    return;
                }
                bp = it->second;
            }
            std::map<uint32_t, uint32_t> bag;
            std::map<uint32_t, int64_t> cds;
            uint64_t asset_ver = 0;
            if (!game_logic_5.ExportRuntimeState(req_copy.player_id(), &bag, &cds,
                                                          &asset_ver)) {
                rsp->set_ok(false);
                rsp->set_error_code("EXPORT_FAILED");
                rsp->set_message("runtime export failed");
                return;
            }
            auto *snap = rsp->mutable_snapshot();
            snap->set_player_id(req_copy.player_id());
            snap->set_session_id(bp.session_id);
            snap->set_fence_token(bp.fence_token);
            snap->set_generation(bp.generation);
            snap->set_source_gamelogic_id(MapInstanceRegistry::Instance().local_instance_id());
            snap->set_target_gamelogic_id(req_copy.target_gamelogic_id());
            snap->set_source_map_instance_id(bp.map_instance_id);
            snap->set_target_map_instance_id(req_copy.target_map_instance_id());
            snap->set_target_owner_epoch(req_copy.target_owner_epoch());
            snap->set_route_version(bp.route_version);
            snap->set_snapshot_version(1);
            snap->set_transfer_id(req_copy.transfer_id());
            auto *st = snap->mutable_state();
            st->set_last_client_seq(bp.last_client_seq);
            st->set_asset_version(asset_ver);
            for (const auto &kv : bag) {
                if (kv.second == 0)
                    continue;
                auto *e = st->add_bag();
                e->set_item_id(kv.first);
                e->set_count(kv.second);
            }
            for (const auto &kv : cds) {
                auto *e = st->add_skill_cds();
                e->set_skill_id(kv.first);
                e->set_cd_until_ms(kv.second);
            }
            snap->set_checksum(ChecksumRuntimeState(*st));
            game::FullStateSnapshotRsp pub;
            if (game_logic_4.BuildFullStateSnapshot(req_copy.player_id(), 0, &pub) &&
                pub.ok()) {
                std::string bytes;
                if (pub.SerializeToString(&bytes))
                    rsp->set_public_full_snapshot(bytes);
            }
            rsp->set_ok(true);
            rsp->set_message("exported");
            LOG_INFO << "ExportPlayerSnapshot player=" << req_copy.player_id()
                     << " transfer=" << req_copy.transfer_id() << " bag=" << st->bag_size()
                     << " client_seq=" << bp.last_client_seq;
        })) {
        brpc::ClosureGuard g(closure);
        rsp->set_ok(false);
        rsp->set_error_code("ERR_OVERLOAD");
        rsp->set_message("player serial queue full");
    }
}

void GameLogicServiceImpl::ImportPlayerSnapshot(::google::protobuf::RpcController *controller,
                                                const ::glrpc::ImportPlayerSnapshotRequest *request,
                                                ::glrpc::ImportPlayerSnapshotResponse *response,
                                                ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || !request->has_snapshot() || request->snapshot().player_id() == 0) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        return;
    }
    const auto req_copy = *request;
    const uint64_t pid = request->snapshot().player_id();
    done_guard.release();
    auto *rsp = response;
    auto *closure = done;
    if (!PlayerSerialQueue::Instance().TryPost(pid, [req_copy, rsp, closure]() {
            IGameLogic &game_logic_3 = GameLogic::Instance();
            IGameLogic &game_logic_2 = GameLogic::Instance();
            IMapRuntime &map_runtime_1 = MapRuntime::Instance();
            IGameLogic &game_logic_1 = GameLogic::Instance();
            brpc::ClosureGuard g(closure);
            const auto &snap = req_copy.snapshot();
            if (!snap.target_gamelogic_id().empty() &&
                snap.target_gamelogic_id() != MapInstanceRegistry::Instance().local_instance_id()) {
                rsp->set_ok(false);
                rsp->set_error_code("ERR_WRONG_GAMELOGIC_OWNER");
                rsp->set_message("import target mismatch");
                return;
            }
            const std::string expect = ChecksumRuntimeState(snap.state());
            if (!snap.checksum().empty() && snap.checksum() != expect) {
                rsp->set_ok(false);
                rsp->set_error_code("CHECKSUM_MISMATCH");
                rsp->set_message("snapshot checksum mismatch");
                return;
            }
            {
                std::lock_guard<std::mutex> lk(g_bound_mu);
                auto it = g_bound.find(snap.player_id());
                if (it == g_bound.end()) {
                    rsp->set_ok(false);
                    rsp->set_error_code("NOT_BOUND");
                    rsp->set_message("import requires Bind/Prepare first");
                    return;
                }
                if (!it->second.last_import_checksum.empty() &&
                    it->second.last_import_checksum == snap.checksum()) {
                    rsp->set_ok(true);
                    rsp->set_already_applied(true);
                    rsp->set_message("import idempotent");
                    game_logic_3.SetAoiHold(snap.player_id(), false);
                    return;
                }
            }
            std::map<uint32_t, uint32_t> bag;
            std::map<uint32_t, int64_t> cds;
            for (const auto &e : snap.state().bag())
                bag[e.item_id()] = e.count();
            for (const auto &e : snap.state().skill_cds())
                cds[e.skill_id()] = e.cd_until_ms();
            if (!game_logic_2.ImportRuntimeState(snap.player_id(), bag, cds,
                                                          snap.state().asset_version())) {
                rsp->set_ok(false);
                rsp->set_error_code("IMPORT_FAILED");
                return;
            }
            {
                std::lock_guard<std::mutex> lk(g_bound_mu);
                auto it = g_bound.find(snap.player_id());
                if (it != g_bound.end()) {
                    const bool reconnect =
                        snap.transfer_id().find("reconnect") != std::string::npos;
                    it->second.last_client_seq = reconnect ? 0 : snap.state().last_client_seq();
                    if (reconnect)
                        it->second.last_response_frame.clear();
                    it->second.last_import_checksum =
                        snap.checksum().empty() ? expect : snap.checksum();
                    it->second.frozen = false;
                    if (!snap.transfer_id().empty())
                        it->second.transfer_id = snap.transfer_id();
                    if (snap.target_map_instance_id() != 0)
                        it->second.map_instance_id = snap.target_map_instance_id();
                    if (snap.target_owner_epoch() != 0)
                        it->second.map_owner_epoch = snap.target_owner_epoch();
                }
            }
            const bool reconnect_snap = snap.transfer_id().find("reconnect") != std::string::npos;
            if (reconnect_snap)
                map_runtime_1.ResetClientSeq(snap.player_id());
            game_logic_1.SetAoiHold(snap.player_id(), false);
            rsp->set_ok(true);
            rsp->set_already_applied(false);
            rsp->set_message("imported");
            LOG_INFO << "ImportPlayerSnapshot player=" << snap.player_id()
                     << " transfer=" << snap.transfer_id()
                     << " client_seq=" << snap.state().last_client_seq();
        })) {
        brpc::ClosureGuard g(closure);
        rsp->set_ok(false);
        rsp->set_error_code("ERR_OVERLOAD");
        rsp->set_message("player serial queue full");
    }
}
