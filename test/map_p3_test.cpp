/**
 * P3：SwitchLine 原子迁占位、排队票、DRAINING 拒新进、热迁换 Owner。
 */
#include "TestIsolation.h"
#include "PlacementStore.h"
#include "RedisConfigPath.h"
#include "RedisPool.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <unistd.h>

namespace {

int Fail(const char *msg) {
    std::printf("FAIL %s\n", msg);
    return 1;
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
    return redis_pool_2.Init(host, port, password, 8);
}

ResolveOrCreateInput LineIn(uint64_t tpl, uint64_t player, uint32_t line_no = 0,
                            uint64_t inst = 0) {
    ResolveOrCreateInput in;
    in.realm_id = 1;
    in.map_template_id = tpl;
    in.map_instance_id = inst;
    in.player_id = player;
    in.kind = "LINE";
    in.line_no = line_no;
    in.soft_cap = 2;
    in.hard_cap = 2;
    in.max_lines = 8;
    in.operation_id = "p3-" + std::to_string(player) + "-" + std::to_string(tpl);
    return in;
}

}  // namespace

int main() {
    if (RejectUnisolatedTest())
        return 1;
    if (!InitRedisPoolFromCnf()) {
        std::printf("FAIL map_p3_test (Redis unavailable)\n");
        return 1;
    }
    const std::string prefix =
        "lunaserver:test:map_p3:" + std::to_string(static_cast<unsigned long long>(::getpid())) + ":";
    IPlacementStore &placement_25 = PlacementStore::Instance();
    if (!placement_25.InitFromSessionPrefix(prefix))
        return Fail("PlacementStore init");
    IPlacementStore &placement_24 = PlacementStore::Instance();
    placement_24.SetLogicOwners({"gl-0", "gl-1"});

    const uint64_t tpl = 2101000ULL + static_cast<uint64_t>(::getpid() % 100000);

    ResolveOrCreateResult a, b, c;
    IPlacementStore &placement_23 = PlacementStore::Instance();
    if (!placement_23.ResolveOrCreate(LineIn(tpl, 81001), &a) || !a.ok)
        return Fail("line1 p1");
    IPlacementStore &placement_22 = PlacementStore::Instance();
    if (!placement_22.ResolveOrCreate(LineIn(tpl, 81002), &b) || !b.ok)
        return Fail("line1 p2");
    if (b.placement.line_no != a.placement.line_no)
        return Fail("same first line");
    IPlacementStore &placement_21 = PlacementStore::Instance();
    if (!placement_21.ResolveOrCreate(LineIn(tpl, 81003), &c) || !c.ok)
        return Fail("auto new line");
    if (c.placement.line_no == a.placement.line_no)
        return Fail("p3 must be new line");

    SwitchLineInput sw;
    sw.realm_id = 1;
    sw.map_template_id = tpl;
    sw.player_id = 81003;
    sw.line_no = a.placement.line_no;
    sw.soft_cap = 2;
    sw.hard_cap = 2;
    sw.operation_id = "switch-full";
    ResolveOrCreateResult swf;
    IPlacementStore &placement_20 = PlacementStore::Instance();
    if (placement_20.SwitchLine(sw, &swf) || swf.ok)
        return Fail("switch onto full line should fail");
    if (swf.error_code != "ERR_MAP_LINE_FULL")
        return Fail("switch full code");

    IPlacementStore &placement_19 = PlacementStore::Instance();
    placement_19.ReleaseByPlayer(81002);
    sw.operation_id = "switch-ok";
    ResolveOrCreateResult swo;
    IPlacementStore &placement_18 = PlacementStore::Instance();
    if (!placement_18.SwitchLine(sw, &swo) || !swo.ok)
        return Fail("switch after slot free");
    if (swo.placement.line_no != a.placement.line_no)
        return Fail("switch target line");
    if (swo.placement.map_instance_id != a.placement.map_instance_id)
        return Fail("switch target instance");
    IPlacementStore &placement_17 = PlacementStore::Instance();
    if (placement_17.Occupancy(c.placement.map_instance_id) != 0)
        return Fail("old line occupancy");

    EnqueueMapInput eq;
    eq.realm_id = 1;
    eq.map_template_id = tpl;
    eq.player_id = 81004;
    eq.line_no = a.placement.line_no;
    eq.hard_cap = 2;
    EnqueueMapResult eqr;
    IPlacementStore &placement_16 = PlacementStore::Instance();
    if (!placement_16.EnqueueMap(eq, &eqr) || !eqr.ok)
        return Fail("enqueue");
    if (eqr.queue_token.empty() || eqr.queue_position != 1)
        return Fail("enqueue token/pos");
    EnqueueMapInput poll = eq;
    poll.queue_token = eqr.queue_token;
    EnqueueMapResult polr;
    IPlacementStore &placement_15 = PlacementStore::Instance();
    if (!placement_15.EnqueueMap(poll, &polr) || !polr.ok)
        return Fail("poll queue");
    if (polr.queue_token != eqr.queue_token)
        return Fail("poll token");

    ResolveOrCreateInput redeem = LineIn(tpl, 81004, a.placement.line_no);
    redeem.queue_token = eqr.queue_token;
    redeem.operation_id = "redeem-not-ready";
    ResolveOrCreateResult rnr;
    IPlacementStore &placement_14 = PlacementStore::Instance();
    if (placement_14.ResolveOrCreate(redeem, &rnr) || rnr.ok)
        return Fail("redeem while full");
    if (rnr.error_code != "ERR_QUEUE_NOT_READY" && rnr.error_code != "ERR_MAP_LINE_FULL")
        return Fail("redeem blocked code");

    IPlacementStore &placement_13 = PlacementStore::Instance();
    placement_13.ReleaseByPlayer(81001);
    redeem.operation_id = "redeem-ok";
    ResolveOrCreateResult rok;
    IPlacementStore &placement_12 = PlacementStore::Instance();
    if (!placement_12.ResolveOrCreate(redeem, &rok) || !rok.ok)
        return Fail("redeem after free");
    if (rok.placement.map_instance_id != a.placement.map_instance_id)
        return Fail("redeem instance");

    PlacementRecord drained;
    std::string derr;
    IPlacementStore &placement_11 = PlacementStore::Instance();
    if (!placement_11.Drain(a.placement.map_instance_id, "test", &drained, &derr))
        return Fail("drain");
    if (drained.state != PlacementState::Draining)
        return Fail("drain state");
    ResolveOrCreateInput join_drain = LineIn(tpl, 81005, a.placement.line_no);
    join_drain.operation_id = "join-drain";
    ResolveOrCreateResult jd;
    IPlacementStore &placement_10 = PlacementStore::Instance();
    if (placement_10.ResolveOrCreate(join_drain, &jd) || jd.ok)
        return Fail("join draining should fail");

    PlacementRecord migrated;
    std::string merr;
    IPlacementStore &placement_9 = PlacementStore::Instance();
    if (!placement_9.Migrate(a.placement.map_instance_id, "gl-1", 0, "mig-p3",
                                            &migrated, &merr))
        return Fail("migrate after drain");
    if (migrated.owner_logic_server_id != "gl-1")
        return Fail("migrate owner");
    if (migrated.owner_epoch <= drained.owner_epoch)
        return Fail("migrate epoch");

    std::vector<uint64_t> occ;
    IPlacementStore &placement_8 = PlacementStore::Instance();
    if (!placement_8.ListOccupants(a.placement.map_instance_id, &occ))
        return Fail("list occupants");
    if (occ.empty())
        return Fail("occupants after migrate");

    // realm_id=0 与 QueryMapLines 一样落到默认服；空线过期租约仍可切过去并软续租
    {
        const uint64_t tpl_sw = tpl + 80;
        ResolveOrCreateResult p1, p2;
        auto in1 = LineIn(tpl_sw, 88001);
        in1.soft_cap = 1;
        in1.hard_cap = 2;
        auto in2 = LineIn(tpl_sw, 88002);
        in2.soft_cap = 1;
        in2.hard_cap = 2;
        IPlacementStore &placement_7 = PlacementStore::Instance();
        if (!placement_7.ResolveOrCreate(in1, &p1) || !p1.ok)
            return Fail("sw realm p1");
        IPlacementStore &placement_6 = PlacementStore::Instance();
        if (!placement_6.ResolveOrCreate(in2, &p2) || !p2.ok)
            return Fail("sw realm p2");
        if (p2.placement.line_no == p1.placement.line_no)
            return Fail("sw realm need two lines");
        SwitchLineInput sw0;
        sw0.realm_id = 0;
        sw0.map_template_id = tpl_sw;
        sw0.player_id = 88002;
        sw0.line_no = p1.placement.line_no;
        sw0.soft_cap = 2;
        sw0.hard_cap = 2;
        sw0.operation_id = "switch-realm0";
        ResolveOrCreateResult sw0o;
        IPlacementStore &placement_5 = PlacementStore::Instance();
        if (!placement_5.SwitchLine(sw0, &sw0o) || !sw0o.ok)
            return Fail("switch realm_id=0");
        if (sw0o.placement.line_no != p1.placement.line_no)
            return Fail("switch realm0 target");

        const uint64_t tpl_lease = tpl + 81;
        ResolveOrCreateResult a, b;
        auto la = LineIn(tpl_lease, 88101);
        la.soft_cap = 1;
        la.hard_cap = 2;
        auto lb = LineIn(tpl_lease, 88102);
        lb.soft_cap = 1;
        lb.hard_cap = 2;
        IPlacementStore &placement_4 = PlacementStore::Instance();
        if (!placement_4.ResolveOrCreate(la, &a) || !a.ok)
            return Fail("sw lease p1");
        IPlacementStore &placement_3 = PlacementStore::Instance();
        if (!placement_3.ResolveOrCreate(lb, &b) || !b.ok)
            return Fail("sw lease p2");
        IPlacementStore &placement_2 = PlacementStore::Instance();
        placement_2.ReleaseByPlayer(88101);
        IRedisPool &redis_pool_1 = RedisPool::Instance();
        auto rlease = redis_pool_1.Acquire();
        if (!rlease)
            return Fail("sw lease redis");
        const std::string key = prefix + "map:inst:" + std::to_string(a.placement.map_instance_id);
        std::vector<std::string> reply;
        if (!rlease->Eval("redis.call('HSET', KEYS[1], 'leaseUntil', '1') return 1", {key}, {},
                          &reply))
            return Fail("sw lease expire");
        SwitchLineInput swl;
        swl.realm_id = 1;
        swl.map_template_id = tpl_lease;
        swl.player_id = 88102;
        swl.line_no = a.placement.line_no;
        swl.soft_cap = 2;
        swl.hard_cap = 2;
        swl.operation_id = "switch-expired-lease";
        ResolveOrCreateResult swo;
        IPlacementStore &placement_1 = PlacementStore::Instance();
        if (!placement_1.SwitchLine(swl, &swo) || !swo.ok)
            return Fail("switch onto expired lease line");
        if (swo.placement.line_no != a.placement.line_no)
            return Fail("switch expired target line");
        if (swo.placement.lease_until <= 1)
            return Fail("switch must soft-renew lease");
    }

    std::printf("OK map_p3_test switch/queue/drain/migrate\n");
    std::printf("PASS map_p3_test\n");
    return 0;
}
