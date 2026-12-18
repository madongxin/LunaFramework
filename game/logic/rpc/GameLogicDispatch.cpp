/**
 * @file GameLogicDispatch.cpp
 * @brief 请求入队与执行、客户端序号窗口及异步邮件回调。
 */
#include "GameLogicServiceImpl.h"
#include "GameLogicServiceInternal.h"

#include "AoiEvidence.h"
#include "ClientSeqGate.h"
#include "FormalMode.h"
#include "ForwardMetaContext.h"
#include "GameService.h"
#include "Logging.h"
#include "MailService.h"
#include "MapInstanceRegistry.h"
#include "MapRuntime.h"
#include "OpsMetrics.h"
#include "DispatchTiming.h"
#include "PlayerSerialQueue.h"
#include "ServerStats.h"
#include "TraceContext.h"
#include "game.pb.h"

#include <brpc/controller.h>
#include <bthread/countdown_event.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <utility>

using game_logic_service_internal::FenceOk;
using game_logic_service_internal::LocalLogicOk;
using game_logic_service_internal::g_bound;
using game_logic_service_internal::g_bound_mu;

namespace {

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

// 仅记录 MOVE。总耗时与子阶段存在包含关系，不应把各阶段分位数相加。
using DispatchClock = std::chrono::steady_clock;
void RecordMoveStage(AoiMoveStage stage, DispatchClock::time_point start) {
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
        DispatchClock::now() - start).count();
    AoiNoteMoveStage(stage, us, false, false);
}

void ExecuteDispatch(const glrpc::ClientCommand &request, glrpc::CommandResult *response,
                     game::GameRequest *parsed) {
    response->Clear();
    std::string err;
    if (!LocalLogicOk(request.gamelogic_instance_id(), &err)) {
        response->set_ok(false);
        response->set_error_code("ERR_WRONG_GAMELOGIC_OWNER");
        response->set_message(err);
        return;
    }
    const bool measure_move = request.message_type() == "move";
    const auto fence_start = measure_move ? DispatchClock::now() : DispatchClock::time_point{};
    const bool fence_ok = FenceOk(request.player_id(), request.session_id(),
                                  request.fence_token(), request.generation(), &err);
    if (measure_move)
        RecordMoveStage(AoiMoveStage::WorkerFence, fence_start);
    if (!fence_ok) {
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
    // 地图任务结束后才唤醒等待者，parsed 的生命周期与同一栈上的 out_frame 一致。
    // 解析失败走原错误路径，避免绕过前置校验或改变错误返回顺序。
    auto handle = [&]() {
        return parsed ? gameproto::HandleParsedFrame(*parsed, &out_frame)
                      : gameproto::HandleFrame(request.payload(), &out_frame);
    };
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
            OpsMetrics::Instance().IncMoveOverloaded();
            return;
        }
        // std::condition_variable 会占死 brpc 的 pthread，后面的 Move 都进不来。
        // 只把信号放在任务对象里：任务跑完或被丢掉时才 signal，等待方让出 worker。
        auto ev = std::make_shared<bthread::CountdownEvent>();
        std::atomic<bool> ran{false};
        const auto submitted = measure_move ? DispatchClock::now() : DispatchClock::time_point{};
        std::function<void()> task =
            [&, ev, guard = std::shared_ptr<void>(nullptr, [ev](void *) { ev->signal(); })]() {
                if (measure_move)
                    RecordMoveStage(AoiMoveStage::MapQueue, submitted);
                const auto started = measure_move ? DispatchClock::now() : DispatchClock::time_point{};
                ForwardMetaContext::Set(meta);
                ok = handle();
                ForwardMetaContext::Clear();
                if (measure_move)
                    RecordMoveStage(AoiMoveStage::MapHandle, started);
                ran.store(true, std::memory_order_release);
            };
        if (!PlayerSerialQueue::MapMailbox().TryPost(map_key, std::move(task))) {
            response->set_ok(false);
            response->set_error_code("ERR_OVERLOADED");
            response->set_message("map mailbox overloaded");
            if (request.message_type() == "move")
                OpsMetrics::Instance().IncMoveOverloaded();
            return;
        }
        ev->wait();
        // 包含投递、地图排队、执行与唤醒；已投递但被取消的任务也占用玩家线程。
        if (measure_move)
            RecordMoveStage(AoiMoveStage::MapRoundTrip, submitted);
        if (!ran.load(std::memory_order_acquire)) {
            response->set_ok(false);
            response->set_error_code("ERR_OVERLOADED");
            response->set_message("map mailbox dropped");
            if (request.message_type() == "move")
                OpsMetrics::Instance().IncMoveOverloaded();
            return;
        }
    } else {
        ForwardMetaContext::Set(meta);
        ok = handle();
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
        MapRuntime::Instance().ResetClientSeq(request.player_id());
        return;
    }
    CommitClientSeq(request.player_id(), request.client_seq(), out_frame);
}

}  // namespace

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
    const bool measure_move = request->message_type() == "move";
    const auto fence_start = measure_move ? DispatchClock::now() : DispatchClock::time_point{};
    const bool fence_ok = FenceOk(request->player_id(), request->session_id(),
                                  request->fence_token(), request->generation(), &err);
    if (measure_move)
        RecordMoveStage(AoiMoveStage::IngressFence, fence_start);
    if (!fence_ok) {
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
            luna::ScopedTrace tr(
                !cmd->trace_id().empty() ? cmd->trace_id() : cmd->trace_context(), "gl",
                cmd->player_id());
            const auto dequeued_at = std::chrono::steady_clock::now();
            const auto queued_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                       dequeued_at - queued_at)
                                       .count();
            // MailClaim：真异步 GameDB，不阻塞同 shard 其他玩家
            game::GameRequest greq;
            const bool parsed = greq.ParseFromString(cmd->payload());
            auto kind = dispatch_timing::Other;
            if (parsed) {
                if (greq.has_move()) kind = dispatch_timing::Move;
                else if (greq.has_release_skill()) kind = dispatch_timing::Skill;
                else if (greq.has_mail_claim() || greq.has_mail_batch_claim()) kind = dispatch_timing::MailClaim;
                else if (greq.has_world_snapshot()) kind = dispatch_timing::Snapshot;
                else if (greq.has_enter_map()) kind = dispatch_timing::Enter;
                else if (greq.has_leave_map()) kind = dispatch_timing::Leave;
            }
            dispatch_timing::Dispatch(kind, queued_us);
            if (queued_us > 20000)
                dispatch_timing::NoteOverlap(kind, queued_at, dequeued_at);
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
            const bool move = parsed && greq.has_move();
            const auto started = move ? DispatchClock::now() : DispatchClock::time_point{};
            ExecuteDispatch(*cmd, rsp, parsed ? &greq : nullptr);
            if (move)
                RecordMoveStage(AoiMoveStage::WorkerBusy, started);
        });
    if (!posted) {
        brpc::ClosureGuard g(closure);
        rsp->Clear();
        rsp->set_ok(false);
        rsp->set_error_code("ERR_OVERLOAD");
        rsp->set_message("player serial queue full");
    }
}
