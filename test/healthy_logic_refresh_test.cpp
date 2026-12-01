/**
 * GameLogic 健康快照三态：Discover 失败保留、成功替换、成功空列表 fail-closed。
 */
#include "TestIsolation.h"
#include "HealthyLogicOwners.h"
#include "HealthyLogicSnapshot.h"
#include "IServiceRegistry.h"
#include "Logging.h"
#include "OpsMetrics.h"
#include "PlacementStore.h"
#include "RedisConfigPath.h"
#include "RedisPool.h"
#include "RedisServiceRegistry.h"
#include "SessionStore.h"
#include "game.pb.h"

#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <fstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

int fails = 0;

void Expect(bool cond, const char *msg) {
    if (!cond) {
        std::printf("FAIL: %s\n", msg);
        ++fails;
    }
}

std::string Trim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' '))
        s.pop_back();
    size_t i = 0;
    while (i < s.size() && s[i] == ' ')
        ++i;
    return s.substr(i);
}

bool InitRedisPoolFromCnf() {
    const std::string &path = RedisConfigPath::RedisCnf();
    std::ifstream in(path);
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
    IRedisPool &redis_pool_2 = RedisPool::Instance();
    return redis_pool_2.Init(host, port, password, 4);
}

}  // namespace

int main() {
    if (RejectUnisolatedTest())
        return 1;
    Logger::setLogLevel(Logger::WARN);
    if (!InitRedisPoolFromCnf()) {
        std::printf("FAIL: Redis unavailable\n");
        return 1;
    }
    ISessionStore &sessions_12 = SessionStore::Instance();
    if (!sessions_12.InitFromConfig()) {
        std::printf("FAIL: SessionStore init\n");
        return 1;
    }
    const std::string prefix =
        "lunaserver:test:hl:" + std::to_string(static_cast<unsigned long long>(::getpid())) + ":";
    IPlacementStore &placement_4 = PlacementStore::Instance();
    if (!placement_4.InitFromSessionPrefix(prefix, 30)) {
        std::printf("FAIL: PlacementStore init\n");
        return 1;
    }
    RedisServiceRegistry::Get().Configure(prefix);
    if (!RedisServiceRegistry::Get().InitFromRedisConfig()) {
        std::printf("FAIL: RedisServiceRegistry init\n");
        return 1;
    }
    HealthyLogicSnapshotStore::Instance().ResetForTest();

    ISessionStore &sessions_11 = SessionStore::Instance();
    sessions_11.SetLogicInstanceIds({"gl-static"});
    IPlacementStore &placement_3 = PlacementStore::Instance();
    placement_3.SetLogicOwners({"gl-static"});

    {
        auto boot = RefreshHealthyLogicOwners(false);
        Expect(boot.status == HealthyLogicRefreshStatus::kNotReady,
               "empty discover before first healthy keeps bootstrap");
        ISessionStore &sessions_10 = SessionStore::Instance();
        const auto ids = sessions_10.LogicInstanceIds();
        bool found = false;
        for (const auto &id : ids)
            found = found || (id == "gl-static");
        Expect(found, "bootstrap static kept");
    }

    IServiceRegistry::ServiceInstance a;
    a.service = "gamelogic";
    a.instance_id = "gl-hl-0";
    a.address = "127.0.0.1:18211";
    a.port = 18211;
    a.status = "UP";
    Expect(RedisServiceRegistry::Get().RegisterInstance(a, 30), "register gl-hl-0");

    auto applied = RefreshHealthyLogicOwners(false);
    Expect(applied.status == HealthyLogicRefreshStatus::kApplied, "refresh applied");
    Expect(applied.instance_count >= 1, "refresh nonempty");
    {
        ISessionStore &sessions_9 = SessionStore::Instance();
        const auto ids = sessions_9.LogicInstanceIds();
        bool found = false;
        for (const auto &id : ids)
            found = found || (id == "gl-hl-0");
        Expect(found, "session owners replaced");
    }

    const uint64_t pid_base =
        920000000ull + static_cast<uint64_t>(::getpid()) * 10ull;
    const uint64_t pid_a = pid_base + 1;
    const uint64_t pid_fresh = pid_base + 2;
    const uint64_t pid_b = pid_base + 3;
    auto logout_pid = [](uint64_t pid) {
        game::LogoutReq lo;
        lo.set_player_id(pid);
        game::LogoutRsp lorsp;
        ISessionStore &sessions_8 = SessionStore::Instance();
        sessions_8.Logout(lo, &lorsp);
    };
    logout_pid(pid_a);
    logout_pid(pid_fresh);
    logout_pid(pid_b);

    AcquireSessionInput ain;
    ain.player_id = pid_a;
    ain.device_id = "dev-hl";
    ain.server_id = 1;
    ain.kick_other_device = true;
    AcquireSessionResult aout;
    ISessionStore &sessions_7 = SessionStore::Instance();
    Expect(sessions_7.AcquireSession(ain, &aout) && aout.ok, "acquire with healthy");
    Expect(aout.gamelogic_instance_id == "gl-hl-0", "acquire routed to discovered");

    IOpsMetrics &ops_2 = OpsMetrics::Instance();
    const uint64_t fail_before = ops_2.logic_discover_fail();
    IRedisPool &redis_pool_1 = RedisPool::Instance();
    redis_pool_1.Shutdown();
    auto failed = RefreshHealthyLogicOwners(false);
    Expect(failed.status == HealthyLogicRefreshStatus::kDiscoverFailed, "discover fail status");
    IOpsMetrics &ops_1 = OpsMetrics::Instance();
    Expect(ops_1.logic_discover_fail() > fail_before, "discover fail metric");
    {
        ISessionStore &sessions_6 = SessionStore::Instance();
        const auto ids = sessions_6.LogicInstanceIds();
        bool found = false;
        for (const auto &id : ids)
            found = found || (id == "gl-hl-0");
        Expect(found, "snapshot kept on discover fail");
    }
    Expect(InitRedisPoolFromCnf(), "redis reinit");
    Expect(RedisServiceRegistry::Get().InitFromRedisConfig(), "registry reinit");

    Expect(RedisServiceRegistry::Get().UnregisterInstance("gamelogic", "gl-hl-0"), "unreg");
    auto emptied = RefreshHealthyLogicOwners(false);
    Expect(emptied.status == HealthyLogicRefreshStatus::kApplied, "empty applied");
    Expect(emptied.instance_count == 0, "empty count");
    ISessionStore &sessions_5 = SessionStore::Instance();
    Expect(sessions_5.LogicInstanceIds().empty(), "session cleared");
    IPlacementStore &placement_2 = PlacementStore::Instance();
    Expect(placement_2.PickHealthyOwner("").empty(), "placement cleared");

    AcquireSessionInput fresh_in = ain;
    fresh_in.player_id = pid_fresh;
    fresh_in.device_id = "dev-hl-fresh";
    AcquireSessionResult empty_out;
    ISessionStore &sessions_4 = SessionStore::Instance();
    Expect(!sessions_4.AcquireSession(fresh_in, &empty_out) && !empty_out.ok,
           "login fail-closed");
    Expect(empty_out.error_code == "NO_HEALTHY_GAMELOGIC", "login error_code");
    ISessionStore &sessions_3 = SessionStore::Instance();
    Expect(!sessions_3.IsPlayerOnline(pid_fresh), "no extra session");

    ResolveOrCreateInput pin;
    pin.realm_id = 1;
    pin.map_template_id = 400000ull + static_cast<uint64_t>(::getpid());
    ResolveOrCreateResult pout;
    IPlacementStore &placement_1 = PlacementStore::Instance();
    Expect(!placement_1.ResolveOrCreate(pin, &pout), "placement fail-closed");
    Expect(pout.error_code == "NO_HEALTHY_GAMELOGIC", "placement error_code");

    IServiceRegistry::ServiceInstance b = a;
    b.instance_id = "gl-hl-1";
    b.address = "127.0.0.1:18212";
    b.port = 18212;
    Expect(RedisServiceRegistry::Get().RegisterInstance(b, 1), "register ttl=1");
    auto recovered = RefreshHealthyLogicOwners(false);
    Expect(recovered.status == HealthyLogicRefreshStatus::kApplied && recovered.instance_count >= 1,
           "recovered");
    AcquireSessionInput ain2 = ain;
    ain2.player_id = pid_b;
    ain2.device_id = "dev-hl-2";
    AcquireSessionResult aout2;
    ISessionStore &sessions_2 = SessionStore::Instance();
    Expect(sessions_2.AcquireSession(ain2, &aout2) && aout2.ok, "acquire after recover");

    std::this_thread::sleep_for(std::chrono::seconds(2));
    auto expired = RefreshHealthyLogicOwners(false);
    Expect(expired.status == HealthyLogicRefreshStatus::kApplied, "ttl refresh");
    Expect(expired.instance_count == 0, "ttl expired empty");
    AcquireSessionResult aout3;
    ain2.device_id = "dev-hl-3";
    ISessionStore &sessions_1 = SessionStore::Instance();
    Expect(!sessions_1.AcquireSession(ain2, &aout3) || !aout3.ok,
           "ttl expired fail-closed");
    Expect(aout3.error_code == "NO_HEALTHY_GAMELOGIC" || !aout3.ok, "ttl error");

    {
        auto stale = std::make_shared<HealthyLogicSnapshot>();
        stale->version = 1;
        stale->state = HealthyLogicSnapshot::State::kActive;
        stale->instance_ids = {"gl-stale"};
        Expect(!HealthyLogicSnapshotStore::Instance().Publish(stale), "old version rejected");
        auto cur = HealthyLogicSnapshotStore::Instance().Current();
        Expect(cur && cur->version > 1, "current version ahead of stale");
        bool has_stale = false;
        for (const auto &id : cur->instance_ids)
            has_stale = has_stale || (id == "gl-stale");
        Expect(!has_stale, "stale ids not applied");
    }

    if (fails) {
        std::printf("healthy_logic_refresh_test FAIL count=%d\n", fails);
        return 1;
    }
    std::printf("OK healthy_logic_refresh_test\n");
    return 0;
}
