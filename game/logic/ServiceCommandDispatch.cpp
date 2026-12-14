/**
 * @brief 好友与邮件的协议入口。查询处理器不触发单例初始化，只有通过准入后才执行。
 */

#include "ServiceCommandDispatch.h"
#include "FormalMode.h"
#include "FriendService.h"
#include "MailService.h"
#include "SessionRpcClient.h"
#include "SessionStore.h"

#include <cstdint>

namespace gamelogic_internal {

ServiceHandler FindFriendHandler(game::GameRequest::BodyCase body) {
    switch (body) {
    case game::GameRequest::kFriendList:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return FriendService::Instance().HandleList(req.friend_list(), rsp);
        };
    case game::GameRequest::kFriendSearch:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return FriendService::Instance().HandleSearch(req.friend_search(), rsp);
        };
    case game::GameRequest::kFriendApply:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return FriendService::Instance().HandleApply(req.friend_apply(), rsp);
        };
    case game::GameRequest::kFriendAccept:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return FriendService::Instance().HandleAccept(req.friend_accept(), rsp);
        };
    case game::GameRequest::kFriendReject:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return FriendService::Instance().HandleReject(req.friend_reject(), rsp);
        };
    case game::GameRequest::kFriendDelete:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return FriendService::Instance().HandleDelete(req.friend_delete(), rsp);
        };
    case game::GameRequest::kFriendRequestList:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return FriendService::Instance().HandleRequestList(req.friend_request_list(), rsp);
        };
    case game::GameRequest::kFriendBlock:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return FriendService::Instance().HandleBlock(req.friend_block(), rsp);
        };
    case game::GameRequest::kFriendUnblock:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return FriendService::Instance().HandleUnblock(req.friend_unblock(), rsp);
        };
    case game::GameRequest::kFriendBlockList:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return FriendService::Instance().HandleBlockList(req.friend_block_list(), rsp);
        };
    default:
        return nullptr;
    }
}

ServiceHandler FindMailboxHandler(game::GameRequest::BodyCase body) {
    switch (body) {
    case game::GameRequest::kMailboxSummary:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return MailService::Instance().HandleMailboxSummary(req.mailbox_summary(), rsp);
        };
    case game::GameRequest::kMailList:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return MailService::Instance().HandleMailList(req.mail_list(), rsp);
        };
    case game::GameRequest::kMailGet:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return MailService::Instance().HandleMailGet(req.mail_get(), rsp);
        };
    case game::GameRequest::kMailRead:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return MailService::Instance().HandleMailRead(req.mail_read(), rsp);
        };
    case game::GameRequest::kMailClaim:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return MailService::Instance().HandleMailClaim(req.mail_claim(), rsp);
        };
    case game::GameRequest::kMailBatchClaim:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return MailService::Instance().HandleMailBatchClaim(req.mail_batch_claim(), rsp);
        };
    case game::GameRequest::kMailFavorite:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return MailService::Instance().HandleMailFavorite(req.mail_favorite(), rsp);
        };
    case game::GameRequest::kMailBatchRead:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return MailService::Instance().HandleMailBatchRead(req.mail_batch_read(), rsp);
        };
    case game::GameRequest::kMailBatchDelete:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return MailService::Instance().HandleMailBatchDelete(req.mail_batch_delete(), rsp);
        };
    case game::GameRequest::kPlayerMailSend:
        return [](const game::GameRequest &req, game::GameResponse *rsp) {
            return MailService::Instance().HandlePlayerMailSend(req.player_mail_send(), rsp);
        };
    default:
        return nullptr;
    }
}

// 与原入口相同，先查开发开关，再查 Session RPC，最后查本地 SessionStore。
bool MailboxSessionAvailable(game::GameResponse *rsp) {
    if (MailDevSkipSession() || SessionRpcClient::Instance().ready() ||
        SessionStore::Instance().Available())
        return true;
    rsp->set_ok(false);
    rsp->set_message("session unavailable");
    return false;
}

bool DispatchMailDelivery(const game::GameRequest &req, game::GameResponse *rsp) {
    return MailService::Instance().HandleMailDeliver(req.mail_deliver(), rsp);
}

}  // namespace gamelogic_internal
