#pragma once

#include "MoveExperiments.h"
#include "game.pb.h"

namespace gamelogic_internal {
// 只处理双层成功的 MOVE。失败、其他响应和已有的诊断信息原样保留。
inline void CompactMoveReply(game::GameResponse &rsp) {
    if (move_experiment::CompactReply() && rsp.has_move() && rsp.ok() && rsp.move().ok() &&
        rsp.error_code().empty() && rsp.move().error_code().empty() && rsp.message() == "ok")
        rsp.clear_message();
}
}  // namespace gamelogic_internal
