/**
 * 阶段二：运行时导出/导入幂等 + checksum
 */
#include "GameLogic.h"
#include "GatewayEnterMapInternal.h"
#include "PublicError.h"
#include "game.pb.h"

#include <cstdio>
#include <map>
#include <string>

namespace {

int g_fail = 0;
void Expect(bool c, const char *m) {
    if (!c) {
        std::printf("FAIL %s\n", m);
        ++g_fail;
    } else {
        std::printf("ok %s\n", m);
    }
}

void TestEnterRouteCopy() {
    game::EnterMapRsp source;
    source.set_ok(true);
    source.set_message("entered");
    source.set_error_code("OK");
    source.set_map_template_id(3);
    source.set_map_instance_id(42);
    source.set_gamelogic_instance_id("gl-1");
    source.set_owner_epoch(5);
    source.set_route_version(6);
    auto check = [&](auto *out) {
        gameproto::enter_internal::CopyEnterRoute(source, out);
        return out->ok() && out->message() == "entered" && out->error_code() == "OK" &&
               out->map_template_id() == 3 && out->map_instance_id() == 42 &&
               out->gamelogic_instance_id() == "gl-1" && out->owner_epoch() == 5 &&
               out->route_version() == 6;
    };
    game::SwitchLineRsp line;
    line.set_line_no(7);
    game::InteractPortalRsp portal;
    portal.set_portal_id("exit");
    Expect(check(&line) && line.line_no() == 7, "switch route preserves line");
    Expect(check(&portal) && portal.portal_id() == "exit", "portal route preserves portal");
}

}  // namespace

int main() {
    TestEnterRouteCopy();
    auto &gl = GameLogic::Instance();
    const uint64_t pid = 88001;
    {
        std::map<uint32_t, uint32_t> bag{{1001, 7}, {1002, 3}};
        std::map<uint32_t, int64_t> cds{{9, 12345}};
        Expect(gl.ImportRuntimeState(pid, bag, cds, 42), "import seed");
    }
    std::map<uint32_t, uint32_t> bag2;
    std::map<uint32_t, int64_t> cds2;
    uint64_t ver = 0;
    Expect(gl.ExportRuntimeState(pid, &bag2, &cds2, &ver), "export");
    Expect(bag2[1001] == 7 && bag2[1002] == 3, "bag preserved");
    Expect(cds2[9] == 12345, "skill cd preserved");
    Expect(ver == 42, "asset version");

    // 只导入了背包，人没有进这台逻辑的图。ok=true 加空视野会把客户端周围的人清掉。
    game::FullStateSnapshotRsp snap;
    Expect(!gl.BuildFullStateSnapshot(pid, &snap), "full snapshot returns false");
    Expect(!snap.ok(), "full snapshot not ok");
    Expect(snap.error_code() == gameproto::kErrAoiResyncRequired, "full snapshot resync required");
    Expect(snap.message() == "snapshot not on this owner", "full snapshot not on this owner");
    Expect(snap.aoi_entities_size() == 0, "full snapshot has no aoi entities");
    Expect(snap.item_ids_size() == 2, "snapshot items");
    Expect(snap.asset_version() == 42, "snapshot asset ver");

    // 覆盖导入
    std::map<uint32_t, uint32_t> bag3{{1001, 1}};
    Expect(gl.ImportRuntimeState(pid, bag3, {}, 43), "reimport");
    bag2.clear();
    Expect(gl.ExportRuntimeState(pid, &bag2, &cds2, &ver) && bag2[1001] == 1 && ver == 43,
           "overwrite");

    if (g_fail) {
        std::printf("FAIL phase2_transfer_snapshot_test fails=%d\n", g_fail);
        return 1;
    }
    std::printf("PASS phase2_transfer_snapshot_test\n");
    return 0;
}
