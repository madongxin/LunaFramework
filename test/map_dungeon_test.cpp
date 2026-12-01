/**
 * P2 DUNGEON：CreateDungeon + 队员校验 + 空本回收。
 */
#include "TestIsolation.h"
#include "PlacementStore.h"
#include "RedisConfigPath.h"
#include "RedisPool.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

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

}  // namespace

int main() {
    if (RejectUnisolatedTest())
        return 1;
    if (!InitRedisPoolFromCnf()) {
        std::printf("FAIL map_dungeon_test (Redis unavailable)\n");
        return 1;
    }
    const std::string prefix =
        "lunaserver:test:map_dungeon:" + std::to_string(static_cast<unsigned long long>(::getpid())) +
        ":";
    IPlacementStore &placement_35 = PlacementStore::Instance();
    if (!placement_35.InitFromSessionPrefix(prefix))
        return Fail("PlacementStore init");
    IPlacementStore &placement_34 = PlacementStore::Instance();
    placement_34.SetLogicOwners({"gl-0", "gl-1"});

    const uint64_t tpl = 2101000ULL + static_cast<uint64_t>(::getpid() % 100000);
    const uint64_t leader = 81001;
    const uint64_t member = 81002;
    const uint64_t stranger = 81003;

    uint64_t line_inst = 0;
    {
        ResolveOrCreateInput lin;
        lin.realm_id = 1;
        lin.map_template_id = tpl + 50;
        lin.player_id = leader;
        lin.kind = "LINE";
        lin.soft_cap = 100;
        lin.hard_cap = 400;
        lin.max_lines = 8;
        lin.min_lines = 1;
        lin.operation_id = "line-before-dungeon";
        ResolveOrCreateResult lout;
        IPlacementStore &placement_33 = PlacementStore::Instance();
        if (!placement_33.ResolveOrCreate(lin, &lout) || !lout.ok)
            return Fail("occupy line before create dungeon");
        line_inst = lout.placement.map_instance_id;
        if (line_inst == 0 || lout.occupancy < 1)
            return Fail("line occupancy before dungeon");
    }

    CreateDungeonInput cin;
    cin.realm_id = 1;
    cin.map_template_id = tpl;
    cin.player_id = leader;
    cin.member_player_ids = {member};
    cin.operation_id = "dungeon-op-1";
    cin.hard_cap = 5;
    cin.empty_close_delay = 1;
    CreateDungeonResult created;
    IPlacementStore &placement_32 = PlacementStore::Instance();
    if (!placement_32.CreateDungeon(cin, &created) || !created.ok)
        return Fail("create dungeon");
    if (created.placement.kind != "DUNGEON" || created.placement.map_instance_id == 0)
        return Fail("create kind/id");
    bool have_leader = false, have_member = false;
    for (uint64_t pid : created.member_player_ids) {
        if (pid == leader)
            have_leader = true;
        if (pid == member)
            have_member = true;
    }
    if (!have_leader || !have_member)
        return Fail("members must include leader and invitee");
    {
        uint64_t still = 0;
        IPlacementStore &placement_31 = PlacementStore::Instance();
        if (!placement_31.GetPlayerPresence(leader, &still) || still != line_inst)
            return Fail("create dungeon must not move occupancy");
        IPlacementStore &placement_30 = PlacementStore::Instance();
        if (placement_30.Occupancy(created.placement.map_instance_id) != 0)
            return Fail("new dungeon occupancy must stay 0 until EnterMap");
    }

    CreateDungeonResult again;
    IPlacementStore &placement_29 = PlacementStore::Instance();
    if (!placement_29.CreateDungeon(cin, &again) || !again.ok)
        return Fail("create dungeon idempotent");
    if (!again.idempotent_hit ||
        again.placement.map_instance_id != created.placement.map_instance_id)
        return Fail("idempotent instance");

    ResolveOrCreateInput enter;
    enter.realm_id = 1;
    enter.map_template_id = tpl;
    enter.map_instance_id = created.placement.map_instance_id;
    enter.player_id = stranger;
    enter.kind = "DUNGEON";
    enter.operation_id = "enter-stranger";
    ResolveOrCreateResult bad;
    IPlacementStore &placement_28 = PlacementStore::Instance();
    if (placement_28.ResolveOrCreate(enter, &bad) || bad.ok)
        return Fail("stranger should fail");
    if (bad.error_code != "ERR_DUNGEON_NOT_MEMBER")
        return Fail("stranger code");

    enter.player_id = member;
    enter.operation_id = "enter-member";
    ResolveOrCreateResult okm;
    IPlacementStore &placement_27 = PlacementStore::Instance();
    if (!placement_27.ResolveOrCreate(enter, &okm) || !okm.ok)
        return Fail("member enter");
    if (okm.placement.map_instance_id != created.placement.map_instance_id)
        return Fail("member instance");
    {
        std::vector<MapDungeonInfo> listed;
        IPlacementStore &placement_26 = PlacementStore::Instance();
        if (!placement_26.ListDungeons(1, tpl, &listed) || listed.size() != 1)
            return Fail("list dungeons after enter");
        if (listed[0].map_instance_id != created.placement.map_instance_id)
            return Fail("list dungeon id");
        if (listed[0].occupancy != 1)
            return Fail("list dungeon occupancy");
        if (listed[0].members_n < 2)
            return Fail("list dungeon members");
        if (listed[0].state != "READY")
            return Fail("list dungeon state");
    }

    IPlacementStore &placement_25 = PlacementStore::Instance();
    if (!placement_25.ReleaseByPlayer(member))
        return Fail("release member");

    const int64_t now = static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    std::vector<uint64_t> closed;
    IPlacementStore &placement_24 = PlacementStore::Instance();
    if (!placement_24.CloseIdleInstances(now, 16, &closed))
        return Fail("close idle too early call");
    if (!closed.empty())
        return Fail("must not close before delay");

    IPlacementStore &placement_23 = PlacementStore::Instance();
    if (!placement_23.CloseIdleInstances(now + 2, 16, &closed))
        return Fail("close idle");
    if (closed.size() != 1 || closed[0] != created.placement.map_instance_id)
        return Fail("closed id");

    PlacementRecord rec;
    IPlacementStore &placement_22 = PlacementStore::Instance();
    if (!placement_22.Get(created.placement.map_instance_id, &rec) ||
        rec.state != PlacementState::Closed)
        return Fail("state CLOSED");

    enter.player_id = member;
    enter.operation_id = "enter-after-close";
    ResolveOrCreateResult gone;
    IPlacementStore &placement_21 = PlacementStore::Instance();
    if (placement_21.ResolveOrCreate(enter, &gone) || gone.ok)
        return Fail("enter after close should fail");
    if (gone.error_code != "ERR_DUNGEON_NOT_FOUND")
        return Fail("after close code");
    {
        std::vector<MapDungeonInfo> after;
        IPlacementStore &placement_20 = PlacementStore::Instance();
        if (!placement_20.ListDungeons(1, tpl, &after))
            return Fail("list dungeons after close");
        if (!after.empty())
            return Fail("closed dungeon still listed");
    }

    // LINE 空线：两条线时才关空线
    {
        const uint64_t ltpl = tpl + 9;
        auto line_in = [&](uint64_t player, uint32_t line_no = 0) {
            ResolveOrCreateInput in;
            in.realm_id = 1;
            in.map_template_id = ltpl;
            in.player_id = player;
            in.kind = "LINE";
            in.line_no = line_no;
            in.soft_cap = 1;
            in.hard_cap = 1;
            in.max_lines = 8;
            in.min_lines = 1;
            in.empty_close_delay = 1;
            in.operation_id = "line-idle-" + std::to_string(player);
            return in;
        };
        ResolveOrCreateResult a, b;
        IPlacementStore &placement_19 = PlacementStore::Instance();
        if (!placement_19.ResolveOrCreate(line_in(82001), &a) || !a.ok)
            return Fail("line idle a");
        IPlacementStore &placement_18 = PlacementStore::Instance();
        if (!placement_18.ResolveOrCreate(line_in(82002), &b) || !b.ok)
            return Fail("line idle b");
        if (a.placement.line_no == b.placement.line_no)
            return Fail("need two lines");
        IPlacementStore &placement_17 = PlacementStore::Instance();
        placement_17.ReleaseByPlayer(82002);
        const int64_t lnow = static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
        std::vector<uint64_t> lc;
        IPlacementStore &placement_16 = PlacementStore::Instance();
        if (!placement_16.CloseIdleInstances(lnow + 2, 16, &lc))
            return Fail("line close idle");
        bool found = false;
        for (uint64_t id : lc) {
            if (id == b.placement.map_instance_id)
                found = true;
            if (id == a.placement.map_instance_id)
                return Fail("must keep min_lines line");
        }
        if (!found)
            return Fail("empty extra line not closed");
        IPlacementStore &placement_15 = PlacementStore::Instance();
        placement_15.ReleaseByPlayer(82001);
        lc.clear();
        IPlacementStore &placement_14 = PlacementStore::Instance();
        if (!placement_14.CloseIdleInstances(lnow + 4, 16, &lc))
            return Fail("line last close call");
        for (uint64_t id : lc) {
            if (id == a.placement.map_instance_id)
                return Fail("last line must stay for min_lines");
        }
    }

    // 整图无人时立刻关掉多余空线（不等 empty_close_delay）；幽灵占位可 reclaim。
    {
        const uint64_t etpl = tpl + 11;
        auto ein = [&](uint64_t player, uint32_t line_no = 0) {
            ResolveOrCreateInput in;
            in.realm_id = 1;
            in.map_template_id = etpl;
            in.player_id = player;
            in.kind = "LINE";
            in.line_no = line_no;
            in.soft_cap = 1;
            in.hard_cap = 1;
            in.max_lines = 8;
            in.min_lines = 1;
            in.empty_close_delay = 300;
            in.operation_id = "line-empty-all-" + std::to_string(player);
            return in;
        };
        ResolveOrCreateResult a, b;
        IPlacementStore &placement_13 = PlacementStore::Instance();
        if (!placement_13.ResolveOrCreate(ein(82101), &a) || !a.ok)
            return Fail("empty-all a");
        IPlacementStore &placement_12 = PlacementStore::Instance();
        if (!placement_12.ResolveOrCreate(ein(82102), &b) || !b.ok)
            return Fail("empty-all b");
        if (a.placement.line_no == b.placement.line_no)
            return Fail("empty-all need two lines");
        IPlacementStore &placement_11 = PlacementStore::Instance();
        placement_11.ReleaseByPlayer(82101);
        IPlacementStore &placement_10 = PlacementStore::Instance();
        placement_10.ReleaseByPlayer(82102);
        const int64_t now = static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
        std::vector<uint64_t> closed;
        IPlacementStore &placement_9 = PlacementStore::Instance();
        if (!placement_9.CloseIdleInstances(now, 16, &closed))
            return Fail("empty-all close");
        bool extra_closed = false;
        for (uint64_t id : closed) {
            if (id == a.placement.map_instance_id || id == b.placement.map_instance_id)
                extra_closed = true;
        }
        if (!extra_closed)
            return Fail("empty template must close extra line without delay");
        if (closed.size() > 1)
            return Fail("must keep min_lines when template empty");
        std::vector<MapLineInfo> leftover;
        IPlacementStore &placement_8 = PlacementStore::Instance();
        if (!placement_8.ListLines(1, etpl, &leftover))
            return Fail("empty-all list");
        uint32_t ready_n = 0, leftover_ln = 0;
        for (const auto &r : leftover) {
            if (r.state == "READY") {
                ++ready_n;
                leftover_ln = r.line_no;
            }
        }
        if (ready_n != 1 || leftover_ln != 1)
            return Fail("empty leftover must be line 1");
    }
    {
        ResolveOrCreateInput in;
        in.realm_id = 1;
        in.map_template_id = tpl + 12;
        in.player_id = 82201;
        in.kind = "LINE";
        in.line_no = 0;
        in.soft_cap = 2;
        in.hard_cap = 2;
        in.max_lines = 4;
        in.min_lines = 1;
        in.operation_id = "orphan-pres-82201";
        ResolveOrCreateResult out;
        IPlacementStore &placement_7 = PlacementStore::Instance();
        if (!placement_7.ResolveOrCreate(in, &out) || !out.ok)
            return Fail("orphan reserve");
        IPlacementStore &placement_6 = PlacementStore::Instance();
        if (placement_6.Occupancy(out.placement.map_instance_id) != 1)
            return Fail("orphan occ");
        size_t n = 0;
        for (int i = 0; i < 400 && n < 1; ++i) {
            IPlacementStore &placement_5 = PlacementStore::Instance();
            n += placement_5.ReclaimStaleReservations(
                [](uint64_t pid) { return pid != 82201; }, 16);
        }
        if (n < 1)
            return Fail("orphan reclaim");
        IPlacementStore &placement_4 = PlacementStore::Instance();
        if (placement_4.Occupancy(out.placement.map_instance_id) != 0)
            return Fail("orphan occ after reclaim");
    }
    {
        const uint64_t stpl = tpl + 13;
        auto sin = [&](uint64_t player) {
            ResolveOrCreateInput in;
            in.realm_id = 1;
            in.map_template_id = stpl;
            in.player_id = player;
            in.kind = "LINE";
            in.soft_cap = 2;
            in.hard_cap = 2;
            in.max_lines = 8;
            in.min_lines = 1;
            in.operation_id = "stale-l1-" + std::to_string(player);
            return in;
        };
        ResolveOrCreateResult a;
        IPlacementStore &placement_3 = PlacementStore::Instance();
        if (!placement_3.ResolveOrCreate(sin(82301), &a) || !a.ok)
            return Fail("stale seed");
        if (a.placement.line_no != 1)
            return Fail("stale seed line");
        IPlacementStore &placement_2 = PlacementStore::Instance();
        placement_2.ReleaseByPlayer(82301);
        IRedisPool &redis_pool_1 = RedisPool::Instance();
        auto rlease = redis_pool_1.Acquire();
        if (!rlease)
            return Fail("stale redis");
        const std::string ikey =
            prefix + "map:inst:" + std::to_string(a.placement.map_instance_id);
        const std::string lkey = prefix + "map:line:1:" + std::to_string(stpl) + ":1";
        std::vector<std::string> planted;
        if (!rlease->Eval("redis.call('HSET', KEYS[1], 'state', 'CLOSED') "
                          "redis.call('SET', KEYS[2], ARGV[1]) return 1",
                          {ikey, lkey}, {std::to_string(a.placement.map_instance_id)},
                          &planted))
            return Fail("stale plant");
        rlease = RedisPool::Lease();
        ResolveOrCreateResult b;
        IPlacementStore &placement_1 = PlacementStore::Instance();
        if (!placement_1.ResolveOrCreate(sin(82302), &b) || !b.ok)
            return Fail("stale join");
        if (b.placement.line_no != 1)
            return Fail("stale closed line 1 must not skip to line 2");
    }

    std::printf("OK map_dungeon_test create/member/empty-close/line-min\n");
    std::printf("PASS map_dungeon_test\n");
    return 0;
}
