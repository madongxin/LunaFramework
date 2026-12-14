#pragma once

#include "game.pb.h"

namespace gamelogic_internal {

// 查找阶段不访问服务。空指针表示不属于该领域，处理器返回 false 则表示处理失败。
using ServiceHandler = bool (*)(const game::GameRequest &, game::GameResponse *);
ServiceHandler FindFriendHandler(game::GameRequest::BodyCase body);
ServiceHandler FindMailboxHandler(game::GameRequest::BodyCase body);
bool MailboxSessionAvailable(game::GameResponse *rsp);
bool DispatchMailDelivery(const game::GameRequest &req, game::GameResponse *rsp);

}  // namespace gamelogic_internal
