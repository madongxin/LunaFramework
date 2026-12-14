#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace game {
class GameResponse;
}
namespace gdb {
class FriendOpReq;
class FriendOpRsp;
}

// 好友模块内部边界。命令处理不直接操作 GameDB 客户端或 Gateway 推送通道。
namespace friend_internal {
bool CallFriendOp(const gdb::FriendOpReq &req, gdb::FriendOpRsp *rsp, std::string *err);
bool LoadAllFriendIds(uint64_t player_id, std::vector<uint64_t> *out);
void PushToPlayer(uint64_t player_id, const std::string &message_type, bool reliable,
                  const game::GameResponse &inner);
}  // namespace friend_internal
