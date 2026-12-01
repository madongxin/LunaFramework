/**
 * 阶段二：PlacementRecoveryScheduler — 过期 lease → RECOVERING → Migrate
 */
#include "TestIsolation.h"
#include "PlacementRecoveryScheduler.h"
#include "PlacementStore.h"
#include "RedisConfigPath.h"
#include "RedisPool.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>
#include <unistd.h>

namespace {

std::string Trim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' '))
        s.pop_back();
    size_t i = 0;
    while (i < s.size() && s[i] == ' ')
        ++i;
    return s.substr(i);
}

bool InitRedis() {
    std::ifstream in(RedisConfigPath::RedisCnf());
    if (!in)
        return false;
    std::string host = "127.0.0.1";
    int port = 6379;
    std::string password;
    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#')
            continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = Trim(line.substr(0, eq));
        const std::string val = Trim(line.substr(eq + 1));
        if (key == "ip")
            host = val;
        else if (key == "port")
            port = std::atoi(val.c_str());
        else if (key == "password")
            password = val;
    }
    IRedisPool &redis_pool_1 = RedisPool::Instance();
    return redis_pool_1.Init(host, port, password, 4);
}

int Fail(const char *m) {
    std::printf("FAIL %s\n", m);
    return 1;
}

}  // namespace

int main() {
    if (RejectUnisolatedTest())
        return 1;
    if (!InitRedis()) {
        std::printf("FAIL placement_recovery_test (Redis unavailable)\n");
        return 1;
    }
    // 唯一前缀与 leader id，避免与上次残留互相扫描/抢 leader 干扰
    const std::string prefix =
        TestRedisPrefix() + "placerecovertest:" +
        std::to_string(static_cast<long long>(::getpid())) + ":";
    IPlacementStore &placement_7 = PlacementStore::Instance();
    if (!placement_7.InitFromSessionPrefix(prefix, 2))
        return Fail("init");
    IPlacementStore &placement_6 = PlacementStore::Instance();
    placement_6.SetLogicOwners({"gl-0", "gl-1"});
    PlacementRecoveryScheduler::Instance().SetKeyPrefix(prefix);
    PlacementRecoveryScheduler::Instance().SetInstanceId(
        std::string("placement-recovery-test-") + std::to_string(static_cast<long long>(::getpid())));
    PlacementRecoveryScheduler::Instance().SetLeaderLeaseSec(5);

    ResolveOrCreateInput in;
    in.realm_id = 1;
    in.map_template_id = 9001;
    in.force_new = true;
    in.preferred_owner = "gl-0";
    ResolveOrCreateResult out;
    IPlacementStore &placement_5 = PlacementStore::Instance();
    if (!placement_5.ResolveOrCreate(in, &out) || !out.ok)
        return Fail("create");
    const uint64_t mid = out.placement.map_instance_id;
    const uint64_t epoch = out.placement.owner_epoch;
    const std::string old_owner = out.placement.owner_logic_server_id;
    // 等 lease 过期（Init lease=2s）；大 keyspace 下 SCAN 可能多轮，故显式 expire 后交给 Tick 做 Migrate
    std::this_thread::sleep_for(std::chrono::seconds(3));
    {
        PlacementRecord cur;
        IPlacementStore &placement_4 = PlacementStore::Instance();
        if (!placement_4.Get(mid, &cur))
            return Fail("get after sleep");
        if (cur.lease_until > 0) {
            const int64_t now =
                std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count();
            if (cur.lease_until > now)
                return Fail("lease not expired after sleep");
        }
        PlacementRecord after;
        std::string err;
        IPlacementStore &placement_3 = PlacementStore::Instance();
        if (!placement_3.ExpireLeaseToRecovering(mid, &after, &err))
            return Fail(("expire: " + err).c_str());
        if (after.state != PlacementState::Recovering)
            return Fail("not recovering after expire");
    }

    PlacementRecoveryScheduler::Instance().SetScanCount(512);
    PlacementRecord rec;
    bool switched = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (std::chrono::steady_clock::now() < deadline) {
        PlacementRecoveryScheduler::Instance().Tick();
        IPlacementStore &placement_2 = PlacementStore::Instance();
        if (placement_2.Get(mid, &rec) && rec.state == PlacementState::Ready &&
            !rec.owner_logic_server_id.empty() && rec.owner_logic_server_id != old_owner &&
            rec.owner_epoch > epoch) {
            switched = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!switched) {
        IPlacementStore &placement_1 = PlacementStore::Instance();
        (void)placement_1.Get(mid, &rec);
        std::printf("FAIL owner not switched away from old (owner=%s epoch=%llu state=%d "
                    "leader_skip=%llu)\n",
                    rec.owner_logic_server_id.c_str(), (unsigned long long)rec.owner_epoch,
                    static_cast<int>(rec.state),
                    (unsigned long long)PlacementRecoveryScheduler::Instance().leader_skip());
        return 1;
    }
    if (PlacementRecoveryScheduler::Instance().recover_ok() == 0)
        return Fail("recover_ok counter");

    std::printf("OK placement_recovery_test map=%llu %llu->%llu owner=%s (was %s)\n",
                (unsigned long long)mid, (unsigned long long)epoch,
                (unsigned long long)rec.owner_epoch, rec.owner_logic_server_id.c_str(),
                old_owner.c_str());
    std::printf("PASS placement_recovery_test\n");
    return 0;
}
