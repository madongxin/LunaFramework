#include "EntitySnapshotWriter.h"
#include "MapRuntime.h"
#include "game.pb.h"

#include <cstdio>
#include <cstdlib>

int main() {
    MapEntity e;
    e.player_id = 42;
    e.player_name = "Luna";
    e.x = 3;
    e.y = 4;
    e.z = -5;
    e.aoi_live = true;
    e.aoi_x = 99;
    e.yaw = 90;
    e.hp = 8;
    e.max_hp = 10;
    e.state_seq = 13;
    e.vx = 7;
    e.vz = -2;
    e.move_start_ms = 123;
    e.hero_id = 2;
    e.profession_id = 2;

    for (auto write : {gamelogic_internal::FillEntitySnapshot, gamelogic_internal::FillMoveSnapshot}) {
        if (setenv("LUNASERVER_AOI_EXTRAPOLATE", "1", 1) != 0)
            return 1;
        write(e, nullptr);
        game::EntitySnapshot out;
        write(e, &out);
        if (out.player_id() != 42 || out.player_name() != "Luna" || out.position().x() != 3 ||
            out.position().y() != 4 || out.position().z() != -5 || out.yaw() != 90 ||
            out.hp() != 8 || out.max_hp() != 10 || out.state_seq() != 13 ||
            out.vx() != 7 || out.vz() != -2 || out.move_start_ms() != 123)
            return 2;

        // 关闭外推时，复用消息中的旧字段仍保持原值。
        if (setenv("LUNASERVER_AOI_EXTRAPOLATE", "0", 1) != 0)
            return 3;
        out.set_vx(9);
        out.set_vz(11);
        out.set_move_start_ms(456);
        write(e, &out);
        if (out.vx() != 9 || out.vz() != 11 || out.move_start_ms() != 456)
            return 4;
        out.Clear();
        write(e, &out);
        if (out.player_id() != 42 || out.vx() != 0 || out.vz() != 0 || out.move_start_ms() != 0)
            return 5;
    }
    {
        game::EntitySnapshot enter_snap;
        gamelogic_internal::FillEntitySnapshot(e, &enter_snap);
        if (enter_snap.hero_id() != 2 || enter_snap.profession_id() != 2)
            return 6;
        game::EntitySnapshot move_snap;
        gamelogic_internal::FillMoveSnapshot(e, &move_snap);
        if (move_snap.hero_id() != 0 || move_snap.profession_id() != 0)
            return 7;
    }
    std::puts("entity_snapshot_writer_test PASS");
    return 0;
}
