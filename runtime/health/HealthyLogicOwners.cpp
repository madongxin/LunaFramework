/**
 * @file HealthyLogicOwners.cpp
 * @brief RefreshHealthyLogicOwners：Discover 三态刷新健康 Logic 列表
 */

#include "HealthyLogicOwners.h"

#include "HealthyLogicSnapshot.h"
#include "IServiceRegistry.h"
#include "Logging.h"
#include "OpsMetrics.h"
#include "PlacementStore.h"
#include "RedisServiceRegistry.h"
#include "SessionStore.h"

#include <string>
#include <vector>

namespace {

void ApplyIds(const std::vector<std::string> &ids) {
    ISessionStore &sessions_1 = SessionStore::Instance();
    sessions_1.SetLogicInstanceIds(ids, false);
    IPlacementStore &placement_1 = PlacementStore::Instance();
    placement_1.SetLogicOwners(ids, false);
}

}  // namespace

HealthyLogicRefreshResult RefreshHealthyLogicOwners(bool update_static_addrs) {
    HealthyLogicRefreshResult r;
    if (!RedisServiceRegistry::Get().ready()) {
        r.status = HealthyLogicRefreshStatus::kNotReady;
        IOpsMetrics &ops_6 = OpsMetrics::Instance();
        ops_6.IncLogicDiscoverNotReady();
        return r;
    }
    std::vector<IServiceRegistry::ServiceInstance> insts;
    if (!RedisServiceRegistry::Get().Discover("gamelogic", &insts)) {
        r.status = HealthyLogicRefreshStatus::kDiscoverFailed;
        IOpsMetrics &ops_5 = OpsMetrics::Instance();
        ops_5.IncLogicDiscoverFail();
        LOG_ERROR << "HealthyLogicOwners: Discover failed (keep snapshot)";
        return r;
    }

    std::vector<std::string> ids;
    std::vector<std::string> static_ids;
    std::vector<std::string> static_addrs;
    ids.reserve(insts.size());
    static_ids.reserve(insts.size());
    static_addrs.reserve(insts.size());
    for (const auto &i : insts) {
        if (i.instance_id.empty())
            continue;
        ids.push_back(i.instance_id);
        if (!i.address.empty()) {
            static_ids.push_back(i.instance_id);
            static_addrs.push_back(i.address);
        }
    }
    r.status = HealthyLogicRefreshStatus::kApplied;
    r.instance_count = ids.size();

    if (!ids.empty()) {
        auto cur_same = HealthyLogicSnapshotStore::Instance().Current();
        if (cur_same && cur_same->state == HealthyLogicSnapshot::State::kActive &&
            cur_same->instance_ids == ids) {
            IOpsMetrics &ops_4 = OpsMetrics::Instance();
            ops_4.IncLogicDiscoverOk();
            if (update_static_addrs)
                StaticServiceRegistry::Get().SetStaticAddrs("gamelogic", static_addrs, static_ids);
            return r;
        }
    }

    auto snap = std::make_shared<HealthyLogicSnapshot>();
    snap->source = HealthyLogicSnapshot::Source::kRegistry;
    auto cur = HealthyLogicSnapshotStore::Instance().Current();
    const bool seen_active = cur && cur->state == HealthyLogicSnapshot::State::kActive;

    if (ids.empty()) {
        const bool have_bootstrap = cur && !cur->instance_ids.empty() &&
                                    cur->state != HealthyLogicSnapshot::State::kActive &&
                                    cur->state != HealthyLogicSnapshot::State::kEmpty;
        if (!seen_active && have_bootstrap) {
            IOpsMetrics &ops_3 = OpsMetrics::Instance();
            ops_3.IncLogicDiscoverNotReady();
            r.status = HealthyLogicRefreshStatus::kNotReady;
            LOG_WARN << "HealthyLogicOwners: Discover empty before first healthy set; "
                        "keep bootstrap snapshot";
            return r;
        }
        snap->state = HealthyLogicSnapshot::State::kEmpty;
        snap->instance_ids.clear();
        HealthyLogicSnapshotStore::Instance().Publish(snap);
        ApplyIds({});
        IOpsMetrics &ops_2 = OpsMetrics::Instance();
        ops_2.IncLogicDiscoverEmpty();
        LOG_WARN << "HealthyLogicOwners: Discover empty -> fail-closed "
                    "(NO_HEALTHY_GAMELOGIC)";
        return r;
    }
    snap->state = HealthyLogicSnapshot::State::kActive;
    snap->instance_ids = ids;
    if (!HealthyLogicSnapshotStore::Instance().Publish(snap)) {
        LOG_WARN << "HealthyLogicOwners: stale version ignored";
        return r;
    }
    ApplyIds(ids);
    IOpsMetrics &ops_1 = OpsMetrics::Instance();
    ops_1.IncLogicDiscoverOk();
    LOG_INFO << "HealthyLogicOwners: replaced count=" << ids.size()
             << " version=" << HealthyLogicSnapshotStore::Instance().version();
    if (update_static_addrs)
        StaticServiceRegistry::Get().SetStaticAddrs("gamelogic", static_addrs, static_ids);
    return r;
}
