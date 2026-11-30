/**
 * @file GameLogic.cpp
 * @brief 玩法业务分发与内存态实现（Handle/Bind/AOI/资产同步）
 */

#include "GameLogic.h"

#include "AoiEvidence.h"
#include "AoiHoldGate.h"
#include "AoiPublishQueue.h"
#include "CommandSpec.h"
#include "FormalMode.h"
#include "ForwardMetaContext.h"
#include "FriendService.h"
#include "LogicMetrics.h"
#include "PacketTiming.h"
#include "MapCatalog.h"
#include "MapInstanceRegistry.h"
#include "MapPlacement.h"
#include "MapRuntime.h"
#include "MoveSendConfig.h"
#include "PublicError.h"
#include "SceneKind.h"

#include "MapLineView.h"
#include "PlacementAuthority.h"
#include "PlacementStore.h"
#include "PushReplayStore.h"
#include "SessionStore.h"
#include "AoiRecipientGate.h"
#include "BrpcGameDbRepository.h"
#include "GameLogicPush.h"
#include "GameLogicServiceImpl.h"
#include "GatewayPushClient.h"
#include "OpsMetrics.h"
#include "RpcOffloadPool.h"
#include "SessionRpcClient.h"
#include "session.pb.h"
#include "ConnectionPool.h"
#include "GameDbAssetStore.h"
#include "MailService.h"
#include "PlayerAccountStore.h"
#include "PlayerItemPersistQueue.h"
#include "PlayerItemStore.h"
#include "PlayerProfileStore.h"

#include "Logging.h"
#include "SocialText.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <memory>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <unordered_set>
#include <utility>
#include <vector>
#include "GameLogicEnvConfig.h"
#include "SessionTimingConfig.h"

#include "GameLogicInternal.h"

GameLogic &GameLogic::Instance() {
    static GameLogic g;
    return g;
}

void GameLogic::AdvancePresentedMotion() {
    std::vector<AoiPushBatch> batches;
    MapRuntime::Instance().AdvancePresented(&batches);
    for (const auto &batch : batches) {
        if (!batch.events.empty())
            EmitAoi(batch);
    }
}

void GameLogic::SweepDisconnected() {
    int grace_sec = 45;
    SessionGraceSecFromEnv(&grace_sec);
    AoiPushBatch pushes;
    const size_t n = MapRuntime::Instance().ExpireDisconnected(static_cast<int64_t>(grace_sec) * 1000,
                                                              &pushes);
    if (!pushes.events.empty())
        EmitAoi(pushes);
    if (n > 0)
        LOG_INFO << "GameLogic expired disconnected entities n=" << n;
}

/**
 * GameService::HandleFrame 解析出 GameRequest 后的统一入口。
 * 根据 req.body_case()（protobuf oneof）路由到具体 Handler；
 * 游戏类接口（consume / skill / grant）会先 RequireSessionToken 校验 session_token。
 */
void GameLogic::SetFriendCommandsEnabled(bool enabled) { friend_commands_enabled_ = enabled; }

/** oneof 分发；需 token 的命令先 RequireSessionToken。 */
bool GameLogic::Handle(const game::GameRequest &req, game::GameResponse *rsp) {
    struct LogicHandleTimer {
        std::chrono::steady_clock::time_point t0{std::chrono::steady_clock::now()};
        ~LogicHandleTimer() {
            const auto t1 = std::chrono::steady_clock::now();
            LogicMetrics::RecordHandle(
                std::chrono::duration<double>(t1 - t0).count());
        }
    } timer;

    if (!rsp)
        return false;
    rsp->Clear();
    rsp->set_seq(req.seq());  // 与请求 seq 对齐，便于客户端匹配异步响应
    // Redis/Session 不可用时拒绝邮件。只有非正式环境显式 LUNASERVER_MAIL_DEV_SKIP_SESSION=1 才放行。
    auto mail_session = [&](uint64_t player_id) -> bool {
        if (!MailDevSkipSession()) {
            if (!SessionRpcClient::Instance().ready()) {
                if (!SessionStore::Instance().Available()) {
                    rsp->set_ok(false);
                    rsp->set_message("session unavailable");
                    return false;
                }
            }
        }
        return true;
    };
    switch (req.body_case()) {
    case game::GameRequest::kFriendList:
    case game::GameRequest::kFriendSearch:
    case game::GameRequest::kFriendApply:
    case game::GameRequest::kFriendAccept:
    case game::GameRequest::kFriendReject:
    case game::GameRequest::kFriendDelete:
    case game::GameRequest::kFriendRequestList:
    case game::GameRequest::kFriendBlock:
    case game::GameRequest::kFriendUnblock:
    case game::GameRequest::kFriendBlockList:
        if (!friend_commands_enabled_) {
            LOG_WARN << "[friend] gamelogic rejected friend command seq=" << req.seq();
            rsp->set_ok(false);
            rsp->set_error_code("ERR_WRONG_ROUTE");
            rsp->set_message("friend commands are served by world");
            return false;
        }
        break;
    default:
        break;
    }
    bool token_ok = true;
    if (CommandNeedsSessionToken(req.body_case()) &&
        req.body_case() != game::GameRequest::kMailDeliver) {
        token_ok = RequireSessionToken(req, SessionTokenPlayerId(req), rsp);
        if (!token_ok && req.body_case() != game::GameRequest::kWorldSnapshot)
            return false;
    }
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
            LOG_INFO << "[game] dispatch release_skill seq=" << req.seq();
            PlayerItemPersistQueue::Instance().MarkOnline(req.release_skill().player_id());
            return HandleReleaseSkill(req.release_skill(), rsp);
        case game::GameRequest::kGrantItem:
            LOG_INFO << "[game] dispatch grant_item seq=" << req.seq();
            return HandleGrantItem(req.grant_item(), rsp);
        case game::GameRequest::kEnterMap:
            {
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
        case game::GameRequest::kFriendList:
            return HandleFriendList(req.friend_list(), rsp);
        case game::GameRequest::kFriendSearch:
            return FriendService::Instance().HandleSearch(req.friend_search(), rsp);
        case game::GameRequest::kFriendApply:
            return FriendService::Instance().HandleApply(req.friend_apply(), rsp);
        case game::GameRequest::kFriendAccept:
            return FriendService::Instance().HandleAccept(req.friend_accept(), rsp);
        case game::GameRequest::kFriendReject:
            return FriendService::Instance().HandleReject(req.friend_reject(), rsp);
        case game::GameRequest::kFriendDelete:
            return FriendService::Instance().HandleDelete(req.friend_delete(), rsp);
        case game::GameRequest::kFriendRequestList:
            return FriendService::Instance().HandleRequestList(req.friend_request_list(), rsp);
        case game::GameRequest::kFriendBlock:
            return FriendService::Instance().HandleBlock(req.friend_block(), rsp);
        case game::GameRequest::kFriendUnblock:
            return FriendService::Instance().HandleUnblock(req.friend_unblock(), rsp);
        case game::GameRequest::kFriendBlockList:
            return FriendService::Instance().HandleBlockList(req.friend_block_list(), rsp);
        case game::GameRequest::kGetPlayerBrief:
            return HandleGetPlayerBrief(req.get_player_brief(), rsp);
        case game::GameRequest::kQueryOnlineState:
            return HandleQueryOnlineState(req.query_online_state(), rsp);
        case game::GameRequest::kGetSelfProfile:
            return HandleGetSelfProfile(req.get_self_profile(), rsp);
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
        case game::GameRequest::kMailboxSummary:
            if (!mail_session(req.mailbox_summary().player_id()))
                return false;
            return MailService::Instance().HandleMailboxSummary(req.mailbox_summary(), rsp);
        case game::GameRequest::kMailList:
            if (!mail_session(req.mail_list().player_id()))
                return false;
            return MailService::Instance().HandleMailList(req.mail_list(), rsp);
        case game::GameRequest::kMailGet:
            if (!mail_session(req.mail_get().player_id()))
                return false;
            return MailService::Instance().HandleMailGet(req.mail_get(), rsp);
        case game::GameRequest::kMailRead:
            if (!mail_session(req.mail_read().player_id()))
                return false;
            return MailService::Instance().HandleMailRead(req.mail_read(), rsp);
        case game::GameRequest::kMailClaim:
            if (!mail_session(req.mail_claim().player_id()))
                return false;
            return MailService::Instance().HandleMailClaim(req.mail_claim(), rsp);
        case game::GameRequest::kMailBatchClaim:
            if (!mail_session(req.mail_batch_claim().player_id()))
                return false;
            return MailService::Instance().HandleMailBatchClaim(req.mail_batch_claim(), rsp);
        case game::GameRequest::kMailFavorite:
            if (!mail_session(req.mail_favorite().player_id()))
                return false;
            return MailService::Instance().HandleMailFavorite(req.mail_favorite(), rsp);
        case game::GameRequest::kMailBatchRead:
            if (!mail_session(req.mail_batch_read().player_id()))
                return false;
            return MailService::Instance().HandleMailBatchRead(req.mail_batch_read(), rsp);
        case game::GameRequest::kMailBatchDelete:
            if (!mail_session(req.mail_batch_delete().player_id()))
                return false;
            return MailService::Instance().HandleMailBatchDelete(req.mail_batch_delete(), rsp);
        case game::GameRequest::kPlayerMailSend:
            if (!mail_session(req.player_mail_send().sender_player_id()))
                return false;
            return MailService::Instance().HandlePlayerMailSend(req.player_mail_send(), rsp);
        case game::GameRequest::kMailDeliver:
            // TCP 投递仅作联调；Formal/默认拒绝（系统投递走 MailService::Deliver / 内部 brpc）
            if (!AllowUnsafeDebugCommandsEnv()) {
                rsp->set_ok(false);
                rsp->set_message("ERR_COMMAND_FORBIDDEN");
                return false;
            }
            if (!RequireSessionToken(req, req.mail_deliver().receiver_id(), rsp))
                return false;
            return MailService::Instance().HandleMailDeliver(req.mail_deliver(), rsp);
        default:
            rsp->set_ok(false);
            rsp->set_message("unknown or empty request body");
            return false;
    }
}
