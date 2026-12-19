#include "EntitySnapshotWriter.h"

#include "MapRuntime.h"
#include "MoveSendConfig.h"
#include "game.pb.h"

namespace gamelogic_internal {

namespace {

void FillCommonSnapshotFields(const MapEntity &e, game::EntitySnapshot *out) {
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

}  // namespace

void FillEntitySnapshot(const MapEntity &e, game::EntitySnapshot *out) {
    if (!out)
        return;
    FillCommonSnapshotFields(e, out);
    // 职业与外观仅在低频 ENTER / 全量快照中下发，禁止污染高频 MOVE 带宽。
    out->set_hero_id(e.hero_id);
    out->set_profession_id(e.profession_id != 0 ? e.profession_id : 1u);
}

void FillMoveSnapshot(const MapEntity &e, game::EntitySnapshot *out) {
    if (!out)
        return;
    // op=2 MOVE 明确不写入 hero_id / profession_id（proto3 默认 0 不编码，零字节增量）。
    FillCommonSnapshotFields(e, out);
}

}  // namespace gamelogic_internal
