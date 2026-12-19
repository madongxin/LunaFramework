#pragma once

#include "game.pb.h"

namespace command_test {

// 独立于生产 CommandSpec 的预期。新增 oneof 分支时，需明确路由、客户端准入和令牌身份。
// Local 仅表示不经 GlobalService，包含由 Gateway 自行处理的命令。
enum class Route { Local, Global, Friend, Mailbox, Delivery };
enum class Access { PreAuth, Bound, Both, Debug };
enum class Token { None, Player, Sender, Receiver };

struct Contract {
    game::GameRequest::BodyCase body;
    Route route;
    Access access;
    Token token;
};

using Request = game::GameRequest;
inline constexpr Contract kCommands[] = {
    {Request::kConsumeItem, Route::Local, Access::Bound, Token::Player},
    {Request::kReleaseSkill, Route::Local, Access::Bound, Token::Player},
    {Request::kEnterMap, Route::Local, Access::Bound, Token::Player},
    {Request::kLeaveMap, Route::Local, Access::Bound, Token::Player},
    {Request::kMapPing, Route::Local, Access::Bound, Token::Player},
    {Request::kInteractPortal, Route::Local, Access::Bound, Token::Player},
    {Request::kGetSelfProfile, Route::Local, Access::Bound, Token::Player},
    {Request::kMove, Route::Local, Access::Bound, Token::Player},
    {Request::kWorldSnapshot, Route::Local, Access::Bound, Token::Player},
    {Request::kRespawn, Route::Local, Access::Bound, Token::Player},
    {Request::kSelectHero, Route::Local, Access::Bound, Token::Player},

    {Request::kGrantItem, Route::Local, Access::Debug, Token::Player},

    {Request::kLogin, Route::Local, Access::PreAuth, Token::None},
    {Request::kReconnect, Route::Local, Access::PreAuth, Token::None},
    {Request::kAccountLogin, Route::Local, Access::PreAuth, Token::None},
    {Request::kListCharacters, Route::Local, Access::PreAuth, Token::None},
    {Request::kCreateCharacter, Route::Local, Access::PreAuth, Token::None},
    {Request::kDeleteCharacter, Route::Local, Access::PreAuth, Token::None},
    {Request::kRegister, Route::Local, Access::PreAuth, Token::None},
    {Request::kClientHello, Route::Local, Access::PreAuth, Token::None},

    {Request::kHeartbeat, Route::Local, Access::Both, Token::None},

    {Request::kValidateSession, Route::Local, Access::Debug, Token::None},
    {Request::kCheckOnline, Route::Local, Access::Debug, Token::None},
    {Request::kFlushBag, Route::Local, Access::Debug, Token::None},

    {Request::kLogout, Route::Local, Access::Bound, Token::None},
    {Request::kPushAck, Route::Local, Access::Bound, Token::None},
    {Request::kQueryMapLines, Route::Local, Access::Bound, Token::None},
    {Request::kCreateDungeon, Route::Local, Access::Bound, Token::None},
    {Request::kSwitchLine, Route::Local, Access::Bound, Token::None},
    {Request::kEnqueueMap, Route::Local, Access::Bound, Token::None},

    {Request::kChatSend, Route::Global, Access::Bound, Token::Player},
    {Request::kGetPlayerBrief, Route::Global, Access::Bound, Token::Player},
    {Request::kQueryOnlineState, Route::Global, Access::Bound, Token::Player},

    {Request::kFriendList, Route::Friend, Access::Bound, Token::Player},
    {Request::kFriendSearch, Route::Friend, Access::Bound, Token::Player},
    {Request::kFriendApply, Route::Friend, Access::Bound, Token::Player},
    {Request::kFriendAccept, Route::Friend, Access::Bound, Token::Player},
    {Request::kFriendReject, Route::Friend, Access::Bound, Token::Player},
    {Request::kFriendDelete, Route::Friend, Access::Bound, Token::Player},
    {Request::kFriendRequestList, Route::Friend, Access::Bound, Token::Player},
    {Request::kFriendBlock, Route::Friend, Access::Bound, Token::Player},
    {Request::kFriendUnblock, Route::Friend, Access::Bound, Token::Player},
    {Request::kFriendBlockList, Route::Friend, Access::Bound, Token::Player},

    {Request::kMailboxSummary, Route::Mailbox, Access::Bound, Token::Player},
    {Request::kMailList, Route::Mailbox, Access::Bound, Token::Player},
    {Request::kMailGet, Route::Mailbox, Access::Bound, Token::Player},
    {Request::kMailRead, Route::Mailbox, Access::Bound, Token::Player},
    {Request::kMailClaim, Route::Mailbox, Access::Bound, Token::Player},
    {Request::kMailBatchClaim, Route::Mailbox, Access::Bound, Token::Player},
    {Request::kMailFavorite, Route::Mailbox, Access::Bound, Token::Player},
    {Request::kMailBatchRead, Route::Mailbox, Access::Bound, Token::Player},
    {Request::kMailBatchDelete, Route::Mailbox, Access::Bound, Token::Player},

    {Request::kPlayerMailSend, Route::Mailbox, Access::Bound, Token::Sender},

    {Request::kMailDeliver, Route::Delivery, Access::Debug, Token::Receiver},
};

}  // namespace command_test
