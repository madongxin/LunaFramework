/**
 * @brief 业务分发入口。保留好友归属检查、会话验证与世界快照的断线例外。
 */

#include "GameLogicInternal.h"
#include "FormalMode.h"
#include "LogicMetrics.h"
#include "Logging.h"
#include "MapRuntime.h"
#include "PlayerItemPersistQueue.h"
#include "PublicError.h"
#include "ServiceCommandDispatch.h"
#include "SessionTimingConfig.h"

#include <chrono>
#include <string>
#include <vector>

GameLogic &GameLogic::Instance() {
    static GameLogic g;
    return g;
}

void GameLogic::AdvancePresentedMotion() {
    IMapRuntime &runtime = MapRuntime::Instance();
    std::vector<AoiPushBatch> batches;
    runtime.AdvancePresented(&batches);
    for (const auto &batch : batches) {
        if (!batch.events.empty())
            EmitAoi(batch);
    }
}

void GameLogic::SweepDisconnected() {
    int grace_sec = 45;
    SessionGraceSecFromEnv(&grace_sec);
    AoiPushBatch pushes;
    const size_t n =
        MapRuntime::Instance().ExpireDisconnected(static_cast<int64_t>(grace_sec) * 1000, &pushes);
    if (!pushes.events.empty())
        EmitAoi(pushes);
    if (n > 0)
        LOG_INFO << "GameLogic expired disconnected entities n=" << n;
}

void GameLogic::SetFriendCommandsEnabled(bool enabled) { friend_commands_enabled_ = enabled; }

/** oneof 分发；需 token 的命令先 RequireSessionToken。 */
bool GameLogic::Handle(const game::GameRequest &req, game::GameResponse *rsp) {
    struct LogicHandleTimer {
        std::chrono::steady_clock::time_point t0{std::chrono::steady_clock::now()};
        ~LogicHandleTimer() {
            const auto t1 = std::chrono::steady_clock::now();
            LogicMetrics::RecordHandle(std::chrono::duration<double>(t1 - t0).count());
        }
    } timer;

    if (!rsp)
        return false;
    rsp->Clear();
    rsp->set_seq(req.seq());  // 与请求 seq 对齐，便于客户端匹配异步响应

    const auto friend_handler = gamelogic_internal::FindFriendHandler(req.body_case());
    if (friend_handler && !friend_commands_enabled_) {
        LOG_WARN << "[friend] gamelogic rejected friend command seq=" << req.seq();
        rsp->set_ok(false);
        rsp->set_error_code("ERR_WRONG_ROUTE");
        rsp->set_message("friend commands are served by world");
        return false;
    }
    bool token_ok = true;
    if (CommandNeedsSessionToken(req.body_case()) &&
        req.body_case() != game::GameRequest::kMailDeliver) {
        token_ok = RequireSessionToken(req, SessionTokenPlayerId(req), rsp);
        if (!token_ok && req.body_case() != game::GameRequest::kWorldSnapshot)
            return false;
    }
    if (friend_handler)
        return friend_handler(req, rsp);

    // 联调投递单独校验接收者，不能走普通邮箱命令的准入路径。
    if (req.body_case() == game::GameRequest::kMailDeliver) {
        // TCP 投递仅作联调；Formal/默认拒绝（系统投递走 MailService::Deliver / 内部 brpc）
        if (!AllowUnsafeDebugCommandsEnv()) {
            rsp->set_ok(false);
            rsp->set_message("ERR_COMMAND_FORBIDDEN");
            return false;
        }
        if (!RequireSessionToken(req, req.mail_deliver().receiver_id(), rsp))
            return false;
        return gamelogic_internal::DispatchMailDelivery(req, rsp);
    }
    if (const auto mailbox = gamelogic_internal::FindMailboxHandler(req.body_case())) {
        if (!gamelogic_internal::MailboxSessionAvailable(rsp))
            return false;
        return mailbox(req, rsp);
    }
    return DispatchPlayerCommand(req, rsp, token_ok);
}

bool GameLogic::DispatchPlayerCommand(const game::GameRequest &req, game::GameResponse *rsp,
                                      bool token_ok) {
    switch (req.body_case()) {
    case game::GameRequest::kLogin:
        return HandleLogin(req.login(), rsp);
    case game::GameRequest::kReconnect:
        return HandleReconnect(req.reconnect(), rsp);
    case game::GameRequest::kValidateSession:
        return HandleValidateSession(req.validate_session(), rsp);
    case game::GameRequest::kCheckOnline:
        return HandleCheckOnline(req.check_online(), rsp);
    case game::GameRequest::kLogout:
        return HandleLogout(req.logout(), rsp);
    case game::GameRequest::kRegister:
        return HandleRegister(req.register_(), rsp);
    case game::GameRequest::kFlushBag:
        return HandleFlushBag(req.flush_bag(), rsp);
    case game::GameRequest::kConsumeItem:
        LOG_INFO << "[game] dispatch consume_item seq=" << req.seq();
        PlayerItemPersistQueue::Instance().MarkOnline(req.consume_item().player_id());
        return HandleConsumeItem(req.consume_item(), rsp);
    case game::GameRequest::kReleaseSkill:
        LOG_DEBUG << "[game] dispatch release_skill seq=" << req.seq();
        PlayerItemPersistQueue::Instance().MarkOnline(req.release_skill().player_id());
        return HandleReleaseSkill(req.release_skill(), rsp);
    case game::GameRequest::kGrantItem:
        LOG_INFO << "[game] dispatch grant_item seq=" << req.seq();
        return HandleGrantItem(req.grant_item(), rsp);
    case game::GameRequest::kEnterMap: {
        const bool ok = HandleEnterMap(req.enter_map(), rsp);
        if (!ok && rsp->has_enter_map() && rsp->enter_map().error_code().empty()) {
            const std::string &m = rsp->enter_map().message();
            if (m.size() >= 4 && m.compare(0, 4, "ERR_") == 0)
                rsp->mutable_enter_map()->set_error_code(m);
        }
        return ok;
    }
    case game::GameRequest::kLeaveMap:
        return HandleLeaveMap(req.leave_map(), rsp);
    case game::GameRequest::kMapPing:
        return HandleMapPing(req.map_ping(), rsp);
    case game::GameRequest::kInteractPortal:
        return HandleInteractPortal(req.interact_portal(), rsp);
    case game::GameRequest::kChatSend:
        return HandleChatSend(req.chat_send(), rsp);
    case game::GameRequest::kGetPlayerBrief:
        return HandleGetPlayerBrief(req.get_player_brief(), rsp);
    case game::GameRequest::kQueryOnlineState:
        return HandleQueryOnlineState(req.query_online_state(), rsp);
    case game::GameRequest::kGetSelfProfile:
        return HandleGetSelfProfile(req.get_self_profile(), rsp);
    case game::GameRequest::kSelectHero:
        return HandleSelectHero(req.select_hero(), rsp);
    case game::GameRequest::kMove:
        return HandleMove(req.move(), rsp);
    case game::GameRequest::kWorldSnapshot:
        if (!token_ok) {
            // 会话已断开、人还在这张图上：客户端会先拉全量快照，不要再回 ERR_INTERNAL。
            const bool still_on_map =
                MapRuntime::Instance().PlayerMap(req.world_snapshot().player_id()) != 0;
            if (!(still_on_map && rsp->error_code() == gameproto::kErrFenceStale))
                return false;
            const uint64_t seq = req.seq();
            rsp->Clear();
            rsp->set_seq(seq);
            LOG_INFO << "world snapshot while session disconnected player="
                     << req.world_snapshot().player_id();
        }
        return HandleWorldSnapshot(req.world_snapshot(), rsp);
    case game::GameRequest::kRespawn:
        return HandleRespawn(req.respawn(), rsp);
    default:
        rsp->set_ok(false);
        rsp->set_message("unknown or empty request body");
        return false;
    }
}
