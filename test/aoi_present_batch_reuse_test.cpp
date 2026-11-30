/**
 * 锁住 AdvancePresented 复用 AoiPushBatch 的当前输出：
 * 每个非空 batch 的 map_instance_id 属于产生它的图，enqueued_ms 仍是 0，
 * events 不会串到另一张图。
 */
#include "Logging.h"
#include "MapRuntime.h"
#include "MapStaticData.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

std::shared_ptr<const MapStaticData> MakeMap() {
    const std::string json = R"JSON({
      "schema_version": 1, "map_template_id": 9103, "scene_name": "Batch", "data_version": 1,
      "bounds_min": [0,0,0], "bounds_max": [400,5,400], "aoi_cell_size": 16.0, "nav_sample_step": 1.0,
      "grid_width": 400, "grid_height": 400, "walkable_rle": [1, 160000],
      "spawn_points": [{"id":"default","position":[80,0,80],"yaw":0}]
    })JSON";
    std::shared_ptr<const MapStaticData> d;
    std::string err;
    if (!MapStaticData::LoadFromJson(json, &d, &err)) {
        std::printf("FAIL map %s\n", err.c_str());
        return nullptr;
    }
    return d;
}

MapEntity Ent(uint64_t id, float x, float z) {
    MapEntity e;
    e.player_id = id;
    e.player_name = "b";
    e.x = x;
    e.y = 0;
    e.z = z;
    e.hp = 100;
    e.max_hp = 100;
    e.move_speed = 10.f;
    e.gateway_instance_id = "gw";
    e.session_id = "s";
    return e;
}

bool Enter(MapRuntime &rt, uint64_t map, const std::shared_ptr<const MapStaticData> &data,
           MapEntity e) {
    AoiPushBatch pushes;
    MapEntity self;
    std::vector<MapEntity> snap;
    std::string err;
    if (!rt.Enter(map, data, e, &self, &snap, &pushes, &err, 1, 50)) {
        std::printf("FAIL enter map=%llu player=%llu %s\n",
                    static_cast<unsigned long long>(map),
                    static_cast<unsigned long long>(e.player_id), err.c_str());
        return false;
    }
    return true;
}

}  // namespace

int main() {
    Logger::setLogLevel(Logger::ERROR);
    ::unsetenv("LUNASERVER_AOI_MEMBERSHIP_UNIFIED");
    ::unsetenv("LUNASERVER_AOI_V2_VISIBLE_SET");
    ::unsetenv("LUNASERVER_AOI_EXTRAPOLATE");
    ::unsetenv("LUNASERVER_AOI_V2_LAYERS");
    auto data = MakeMap();
    if (!data)
        return 1;
    auto &rt = MapRuntime::Instance();
    rt.ClearForTest();
    rt.SetViewRadiusCells(1);
    rt.SetMaxVisible(50);
    const int64_t t0 = 800000;
    MapRuntime::SetNowMsForTest(t0);
    if (!Enter(rt, 1, data, Ent(1, 80.f, 80.f)) || !Enter(rt, 1, data, Ent(2, 81.f, 80.f)))
        return 1;
    if (!Enter(rt, 2, data, Ent(3, 80.f, 80.f)) || !Enter(rt, 2, data, Ent(4, 81.f, 80.f)))
        return 1;

    AoiPushBatch ignore;
    MapEntity conf;
    std::string err;
    if (rt.Move(1, 2, 120.f, 0.f, 80.f, 0.f, 1, t0, &conf, &ignore, &err) != MapMoveReject::Ok) {
        std::printf("FAIL move map1 %s\n", err.c_str());
        return 1;
    }
    if (rt.Move(2, 4, 120.f, 0.f, 80.f, 0.f, 1, t0, &conf, &ignore, &err) != MapMoveReject::Ok) {
        std::printf("FAIL move map2 %s\n", err.c_str());
        return 1;
    }
    MapRuntime::SetNowMsForTest(t0 + 1600);

    // std::move 之后 events 空，整数成员还在。AdvancePresented 只改 map_instance_id。
    {
        AoiPushBatch batch;
        batch.map_instance_id = 1;
        batch.enqueued_ms = 0;
        AoiRecipientEvent ev;
        ev.snapshot.player_id = 2;
        batch.events.push_back(ev);
        std::vector<AoiPushBatch> held;
        held.push_back(std::move(batch));
        batch.map_instance_id = 2;
        if (!batch.events.empty() || batch.enqueued_ms != 0 || batch.map_instance_id != 2 ||
            held.size() != 1 || held[0].events.size() != 1 || held[0].map_instance_id != 1) {
            std::printf("FAIL move reuse events=%zu enqueued=%lld map=%llu\n", batch.events.size(),
                        static_cast<long long>(batch.enqueued_ms),
                        static_cast<unsigned long long>(batch.map_instance_id));
            return 1;
        }
    }

    std::vector<AoiPushBatch> batches;
    rt.AdvancePresented(&batches);
    const std::unordered_set<uint64_t> map1{1, 2};
    const std::unordered_set<uint64_t> map2{3, 4};
    for (const auto &b : batches) {
        if (b.enqueued_ms != 0) {
            std::printf("FAIL enqueued_ms=%lld\n", static_cast<long long>(b.enqueued_ms));
            return 1;
        }
        if (b.events.empty()) {
            std::printf("FAIL empty batch was pushed\n");
            return 1;
        }
        const std::unordered_set<uint64_t> *allow = nullptr;
        if (b.map_instance_id == 1)
            allow = &map1;
        else if (b.map_instance_id == 2)
            allow = &map2;
        else {
            std::printf("FAIL map_instance_id=%llu\n",
                        static_cast<unsigned long long>(b.map_instance_id));
            return 1;
        }
        for (const auto &ev : b.events) {
            if (!allow->count(ev.snapshot.player_id)) {
                std::printf("FAIL event player %llu on map %llu\n",
                            static_cast<unsigned long long>(ev.snapshot.player_id),
                            static_cast<unsigned long long>(b.map_instance_id));
                return 1;
            }
        }
    }
    std::printf("OK aoi_present_batch_reuse batches=%zu\n", batches.size());
    return 0;
}
