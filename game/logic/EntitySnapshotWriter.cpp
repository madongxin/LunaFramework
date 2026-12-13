#include "EntitySnapshotWriter.h"

#include "MapRuntime.h"
#include "MoveSendConfig.h"
#include "game.pb.h"

namespace gamelogic_internal {

void FillEntitySnapshot(const MapEntity &e, game::EntitySnapshot *out) {
    if (!out)
        return;
    out->set_player_id(e.player_id);
    out->set_player_name(e.player_name);
    out->mutable_position()->set_x(e.x);
    out->mutable_position()->set_y(e.y);
    out->mutable_position()->set_z(e.z);
    out->set_yaw(e.yaw);
    out->set_hp(e.hp);
    out->set_max_hp(e.max_hp);
    out->set_state_seq(e.state_seq);
    if (AoiExtrapolateEnabled()) {
        out->set_vx(e.vx);
        out->set_vz(e.vz);
        out->set_move_start_ms(e.move_start_ms);
    }
}

void FillMoveSnapshot(const MapEntity &e, game::EntitySnapshot *out) {
    // 移动与完整实体使用相同字段，保留两个入口以明确调用场景。
    FillEntitySnapshot(e, out);
}

}  // namespace gamelogic_internal
