/**
 * Session 状态机 / 顶号 fence / 重连 / 并发 Acquire（需 Redis）
 */
#include "TestIsolation.h"
#include "SessionStore.h"
#include "PlacementStore.h"
#include "RedisPool.h"
#include "game.pb.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace {

int Fail(const char *msg) {
    std::printf("FAIL %s\n", msg);
    return 1;
}

}  // namespace

int main() {
    if (RejectUnisolatedTest())
        return 1;
    if (SessionStore::kReconnectPrepareTtlSec != 10)
        return Fail("reconnect prepare ttl is not 10s");
    ISessionStore &sessions = SessionStore::Instance();
    if (sessions.Available())
        return Fail("available before init");
    if (!sessions.InitFromConfig()) {
        std::printf("FAIL session_store_test (Redis unavailable)\n");
        return 1;
    }

    const uint64_t pid = 900001;
    // 清理
    game::LogoutReq lo;
    lo.set_player_id(pid);
    game::LogoutRsp lorsp;
    ISessionStore &sessions_93 = SessionStore::Instance();
    sessions_93.Logout(lo, &lorsp);

    game::LoginReq login;
    login.set_player_id(pid);
    login.set_device_id("dev-a");
    login.set_server_id(1);
    login.set_kick_other_device(true);
    game::LoginRsp lrsp;
    ISessionStore &sessions_92 = SessionStore::Instance();
    if (!sessions_92.Login(login, &lrsp) || !lrsp.ok())
        return Fail("login1");
    const std::string token1 = lrsp.token();
    const std::string sid = lrsp.session_id();
    const uint64_t gen1 = lrsp.generation();
    if (token1.empty() || sid.empty() || gen1 == 0)
        return Fail("login fields");

    std::string err;
    ISessionStore &sessions_91 = SessionStore::Instance();
    if (!sessions_91.ValidateToken(pid, token1, &err))
        return Fail("validate online");

    // 顶号：再登录轮换 fence
    login.set_device_id("dev-b");
    game::LoginRsp lrsp2;
    ISessionStore &sessions_90 = SessionStore::Instance();
    if (!sessions_90.Login(login, &lrsp2) || !lrsp2.ok())
        return Fail("login2 replace");
    if (lrsp2.token() == token1)
        return Fail("token not rotated");
    ISessionStore &sessions_89 = SessionStore::Instance();
    if (!sessions_89.ValidateToken(pid, token1, &err)) {
        // old token should fail — good
    } else {
        return Fail("old token still valid");
    }
    ISessionStore &sessions_88 = SessionStore::Instance();
    if (!sessions_88.ValidateToken(pid, lrsp2.token(), &err))
        return Fail("new token invalid");

    const std::string token2 = lrsp2.token();
    const uint64_t gen2 = lrsp2.generation();
    if (gen2 <= gen1)
        return Fail("generation not increased");

    // 断线宽限
    ISessionStore &sessions_87 = SessionStore::Instance();
    if (!sessions_87.MarkDisconnected(pid, token2, gen2))
        return Fail("mark disconnected");
    ISessionStore &sessions_86 = SessionStore::Instance();
    if (sessions_86.ValidateToken(pid, token2, &err))
        return Fail("token valid while DISCONNECTED");

    // 旧 generation 断线回调应忽略（先重连再伪造旧回调）
    game::ReconnectReq rreq;
    rreq.set_player_id(pid);
    rreq.set_session_id(lrsp2.session_id().empty() ? sid : lrsp2.session_id());
    // session_id 在第二次 login 已换新
    rreq.set_session_id(lrsp2.session_id());
    rreq.set_reconnect_ticket(token2);
    game::ReconnectRsp rrsp;
    ISessionStore &sessions_85 = SessionStore::Instance();
    if (!sessions_85.Reconnect(rreq, &rrsp) || !rrsp.ok())
        return Fail("reconnect");
    const std::string token3 = rrsp.token();
    const uint64_t gen3 = rrsp.generation();
    if (token3 == token2 || gen3 <= gen2)
        return Fail("reconnect did not rotate");

    // 迟到的旧 MarkDisconnected
    ISessionStore &sessions_84 = SessionStore::Instance();
    if (sessions_84.MarkDisconnected(pid, token2, gen2))
        return Fail("stale mark should be ignored");
    ISessionStore &sessions_83 = SessionStore::Instance();
    if (!sessions_83.ValidateToken(pid, token3, &err))
        return Fail("new token after stale mark");

    // AcquireSession 返回 GameLogic 路由字段
    ISessionStore &sessions_82 = SessionStore::Instance();
    sessions_82.SetLogicInstanceIds({"gl-0", "gl-1"});
    AcquireSessionInput ain;
    ain.account_id = pid;
    ain.player_id = pid;
    ain.device_id = "dev-route";
    ain.server_id = 1;
    ain.kick_other_device = true;
    ain.gateway_instance_id = "gw-8083";
    AcquireSessionResult aout;
    ISessionStore &sessions_81 = SessionStore::Instance();
    if (!sessions_81.AcquireSession(ain, &aout) || !aout.ok)
        return Fail("AcquireSession");
    if (aout.session_id.empty() || aout.fence_token.empty())
        return Fail("AcquireSession session/fence");
    if (aout.gamelogic_instance_id != "gl-0" && aout.gamelogic_instance_id != "gl-1")
        return Fail("AcquireSession gamelogic_instance_id");
    if (aout.route_version == 0)
        return Fail("AcquireSession route_version");

    {
        AcquireSessionInput ain2 = ain;
        ain2.device_id = "dev-route-2";
        ain2.gateway_instance_id = "gw-8081";
        AcquireSessionResult aout2;
        ISessionStore &sessions_80 = SessionStore::Instance();
        if (!sessions_80.AcquireSession(ain2, &aout2) || !aout2.ok)
            return Fail("second AcquireSession");
        if (!aout2.kicked_previous)
            return Fail("kicked_previous");
        if (aout2.previous_session_id != aout.session_id)
            return Fail("previous_session_id");
        if (aout2.previous_generation != aout.generation)
            return Fail("previous_generation");
        if (aout2.previous_gateway_instance_id != "gw-8083")
            return Fail("previous_gateway");
        if (aout2.previous_fence_token != aout.fence_token)
            return Fail("previous_fence");
        std::string rerr;
        ISessionStore &sessions_79 = SessionStore::Instance();
        if (!sessions_79.RestorePreviousSession(pid, aout2.fence_token, aout2, "",
                                                             &rerr))
            return Fail(("restore previous " + rerr).c_str());
        ISessionStore &sessions_78 = SessionStore::Instance();
        if (!sessions_78.ValidateToken(pid, aout.fence_token, &err))
            return Fail("old fence valid after restore");
    }

    // MarkDisconnected ≠ Logout：仍可在宽限内 Reconnect（换 Gateway）
    ISessionStore &sessions_77 = SessionStore::Instance();
    if (!sessions_77.MarkDisconnected(pid, aout.fence_token, aout.generation))
        return Fail("MarkDisconnected after Acquire");
    game::ReconnectReq r2;
    r2.set_player_id(pid);
    r2.set_session_id(aout.session_id);
    r2.set_reconnect_ticket(aout.fence_token);
    game::ReconnectRsp rr2;
    SessionRecord route;
    ISessionStore &sessions_76 = SessionStore::Instance();
    if (!sessions_76.Reconnect(r2, &rr2, &route) || !rr2.ok())
        return Fail("Reconnect after MarkDisconnected (cross-GW allowed)");
    if (route.gamelogic_instance_id.empty() || route.route_version == 0)
        return Fail("Reconnect route fields");

    // 并发 Acquire：Lua 原子递增 generation，最终只保留一个权威 fence
    const uint64_t pid2 = 900002;
    {
        game::LogoutReq lo2;
        lo2.set_player_id(pid2);
        game::LogoutRsp lorsp2;
        ISessionStore &sessions_75 = SessionStore::Instance();
        sessions_75.Logout(lo2, &lorsp2);
    }
    constexpr int kThreads = 8;
    std::atomic<int> ok_count{0};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
            ISessionStore &sessions_74 = SessionStore::Instance();
        threads.emplace_back([&, i]() {
            AcquireSessionInput cin;
            cin.player_id = pid2;
            cin.device_id = "dev-c-" + std::to_string(i);
            cin.server_id = 1;
            cin.kick_other_device = true;
            cin.gateway_instance_id = "gw-c";
            AcquireSessionResult cout;
            if (sessions_74.AcquireSession(cin, &cout) && cout.ok)
                ok_count.fetch_add(1);
        });
    }
    for (auto &t : threads)
        t.join();
    if (ok_count.load() != kThreads)
        return Fail("concurrent acquire not all ok");
    ISessionStore &sessions_73 = SessionStore::Instance();
    if (!sessions_73.IsPlayerOnline(pid2))
        return Fail("concurrent acquire not online");
    AcquireSessionInput cin2;
    cin2.player_id = pid2;
    cin2.device_id = "dev-final";
    cin2.kick_other_device = true;
    AcquireSessionResult cout2;
    ISessionStore &sessions_72 = SessionStore::Instance();
    if (!sessions_72.AcquireSession(cin2, &cout2) || !cout2.ok)
        return Fail("post-concurrent acquire");
    if (cout2.generation < static_cast<uint64_t>(kThreads + 1))
        return Fail("generation not monotonic under concurrent acquire");

    // operation_id 幂等：同键重试返回同一 session/fence，不产生第二会话
    const uint64_t pid3 = 900003;
    {
        game::LogoutReq lo3;
        lo3.set_player_id(pid3);
        game::LogoutRsp lorsp3;
        ISessionStore &sessions_71 = SessionStore::Instance();
        sessions_71.Logout(lo3, &lorsp3);
    }
    AcquireSessionInput idem;
    idem.player_id = pid3;
    idem.device_id = "dev-idem";
    idem.server_id = 1;
    idem.kick_other_device = true;
    idem.operation_id = "test-acq-idem-900003";
    AcquireSessionResult i1;
    ISessionStore &sessions_70 = SessionStore::Instance();
    if (!sessions_70.AcquireSession(idem, &i1) || !i1.ok)
        return Fail("idem acquire1");
    AcquireSessionResult i2;
    ISessionStore &sessions_69 = SessionStore::Instance();
    if (!sessions_69.AcquireSession(idem, &i2) || !i2.ok)
        return Fail("idem acquire2");
    if (i1.session_id != i2.session_id || i1.fence_token != i2.fence_token ||
        i1.generation != i2.generation)
        return Fail("idem acquire not same session/fence");
    SessionOpStatus st = SessionOpStatus::NotFound;
    std::string kind;
    AcquireSessionResult ig;
    ISessionStore &sessions_68 = SessionStore::Instance();
    if (!sessions_68.GetSessionOperation(idem.operation_id, &st, &kind, &ig) ||
        st != SessionOpStatus::Done || kind != "acquire" || ig.session_id != i1.session_id)
        return Fail("GetSessionOperation acquire");

    // 幂等 DONE 但 Session 已被删：必须重建，不能把幽灵 fence 当成登录成功
    {
        IRedisPool &redis_pool_4 = RedisPool::Instance();
        auto rlease = redis_pool_4.Acquire();
        if (!rlease)
            return Fail("stale-op redis");
        ISessionStore &sessions_67 = SessionStore::Instance();
        const std::string skey = sessions_67.key_prefix() + "session:" +
                                 std::to_string(pid3);
        if (!rlease->Del(skey))
            return Fail("stale-op del session");
        rlease = RedisPool::Lease();
        AcquireSessionResult i3;
        ISessionStore &sessions_66 = SessionStore::Instance();
        if (!sessions_66.AcquireSession(idem, &i3) || !i3.ok)
            return Fail("stale-op reacquire");
        if (i3.fence_token.empty() || i3.fence_token == i1.fence_token)
            return Fail("stale-op must mint new fence");
        SessionRecord live;
        ISessionStore &sessions_65 = SessionStore::Instance();
        if (!sessions_65.PeekSession(pid3, &live) || live.token != i3.fence_token)
            return Fail("stale-op session missing after login");
    }

    // 零健康 GameLogic：AcquireSession fail-closed，不创建半完成 Session
    {
        const uint64_t pid4 = 900004;
        {
            game::LogoutReq lo4;
            lo4.set_player_id(pid4);
            game::LogoutRsp lorsp4;
            ISessionStore &sessions_64 = SessionStore::Instance();
            sessions_64.Logout(lo4, &lorsp4);
        }
        ISessionStore &sessions_63 = SessionStore::Instance();
        sessions_63.SetLogicInstanceIds({});
        AcquireSessionInput empty_in;
        empty_in.player_id = pid4;
        empty_in.device_id = "dev-empty";
        empty_in.server_id = 1;
        empty_in.kick_other_device = true;
        empty_in.preferred_gamelogic_instance_id = "gl-0";
        AcquireSessionResult empty_out;
        ISessionStore &sessions_62 = SessionStore::Instance();
        if (sessions_62.AcquireSession(empty_in, &empty_out) || empty_out.ok)
            return Fail("empty owners acquire should fail");
        if (empty_out.error_code != "NO_HEALTHY_GAMELOGIC")
            return Fail("empty owners error_code");
        ISessionStore &sessions_61 = SessionStore::Instance();
        if (sessions_61.IsPlayerOnline(pid4))
            return Fail("empty owners created session");
        ISessionStore &sessions_60 = SessionStore::Instance();
        sessions_60.SetLogicInstanceIds({"gl-0", "gl-1"});
        AcquireSessionInput ok_in = empty_in;
        ok_in.preferred_gamelogic_instance_id = "gl-dead";
        AcquireSessionResult ok_out;
        ISessionStore &sessions_59 = SessionStore::Instance();
        if (!sessions_59.AcquireSession(ok_in, &ok_out) || !ok_out.ok)
            return Fail("restore owners acquire");
        if (ok_out.gamelogic_instance_id == "gl-dead")
            return Fail("preferred dead owner used");
        if (ok_out.gamelogic_instance_id != "gl-0" && ok_out.gamelogic_instance_id != "gl-1")
            return Fail("restore owners logic id");
    }

    {
        const uint64_t kpid = 900088;
        game::LogoutReq klo;
        klo.set_player_id(kpid);
        game::LogoutRsp klr;
        ISessionStore &sessions_58 = SessionStore::Instance();
        sessions_58.Logout(klo, &klr);
        AcquireSessionInput kin;
        kin.player_id = kpid;
        kin.device_id = "kick-dev";
        kin.server_id = 1;
        kin.kick_other_device = true;
        kin.gateway_instance_id = "gw-0";
        AcquireSessionResult kout;
        ISessionStore &sessions_57 = SessionStore::Instance();
        if (!sessions_57.AcquireSession(kin, &kout) || !kout.ok)
            return Fail("kick setup acquire");
        const std::string old_fence = kout.fence_token;
        const uint64_t old_gen = kout.generation;
        SessionStore::KickResult kr;
        ISessionStore &sessions_56 = SessionStore::Instance();
        if (!sessions_56.Kick(kpid, "e2e", &kr) || !kr.ok)
            return Fail("kick cas");
        if (kr.new_generation <= old_gen)
            return Fail("kick generation");
        if (kr.old_token != old_fence)
            return Fail("kick old token");
        game::ValidateSessionReq v;
        v.set_player_id(kpid);
        v.set_token(old_fence);
        game::ValidateSessionRsp vr;
        ISessionStore &sessions_55 = SessionStore::Instance();
        sessions_55.Validate(v, &vr);
        if (vr.valid())
            return Fail("old fence still valid after kick");
    }

    {
        const uint64_t lpid = 900099;
        game::LogoutReq lo;
        lo.set_player_id(lpid);
        game::LogoutRsp lr;
        ISessionStore &sessions_54 = SessionStore::Instance();
        sessions_54.Logout(lo, &lr);
        AcquireSessionInput lin;
        lin.player_id = lpid;
        lin.device_id = "logout-dev";
        lin.server_id = 1;
        lin.kick_other_device = true;
        lin.gateway_instance_id = "gw-0";
        AcquireSessionResult lout;
        ISessionStore &sessions_53 = SessionStore::Instance();
        if (!sessions_53.AcquireSession(lin, &lout) || !lout.ok)
            return Fail("logout setup acquire");
        game::LogoutReq bad;
        bad.set_player_id(lpid);
        bad.set_token("wrong-fence");
        game::LogoutRsp bad_rsp;
        ISessionStore &sessions_52 = SessionStore::Instance();
        if (sessions_52.Logout(bad, &bad_rsp) && bad_rsp.ok())
            return Fail("logout wrong fence must fail");
        ISessionStore &sessions_51 = SessionStore::Instance();
        if (!sessions_51.IsPlayerOnline(lpid))
            return Fail("wrong fence logout dropped session");
        game::LogoutReq live;
        live.set_player_id(lpid);
        live.set_token(lout.fence_token);
        game::LogoutRsp live_rsp;
        ISessionStore &sessions_50 = SessionStore::Instance();
        if (!sessions_50.Logout(live, &live_rsp) || !live_rsp.ok())
            return Fail("logout live");
        game::LogoutRsp again;
        ISessionStore &sessions_49 = SessionStore::Instance();
        if (!sessions_49.Logout(live, &again) || !again.ok())
            return Fail("logout idempotent");
        if (std::string(again.message()).find("already offline") == std::string::npos &&
            std::string(again.message()) != "logout ok")
            return Fail("logout idempotent message");
        ISessionStore &sessions_48 = SessionStore::Instance();
        if (sessions_48.IsPlayerOnline(lpid))
            return Fail("logout still online");
        // 主动 Logout 已 DEL；随后 MarkDisconnected 不得把 Session 写成 DISCONNECTED。
        ISessionStore &sessions_47 = SessionStore::Instance();
        if (sessions_47.MarkDisconnected(lpid, lout.fence_token, lout.generation))
            return Fail("MarkDisconnected after Logout resurrected");
        game::ReconnectReq rlo;
        rlo.set_player_id(lpid);
        rlo.set_session_id(lout.session_id);
        rlo.set_reconnect_ticket(lout.fence_token);
        game::ReconnectRsp rrlo;
        ISessionStore &sessions_46 = SessionStore::Instance();
        if (sessions_46.Reconnect(rlo, &rrlo) && rrlo.ok())
            return Fail("Reconnect after Logout");
    }

    {
        const std::string setk = SessionStore::Instance().key_prefix() + "online:players";
        IRedisPool &redis_pool_3 = RedisPool::Instance();
        auto lease = redis_pool_3.Acquire();
        if (!lease)
            return Fail("online-set lease");
        if (!lease->SAdd(setk, "900099"))
            return Fail("orphan sadd");
        ISessionStore &sessions_45 = SessionStore::Instance();
        (void)sessions_45.OnlinePlayerCount();
        std::vector<std::string> members;
        if (!lease->SMembers(setk, &members))
            return Fail("online-set smembers");
        if (std::find(members.begin(), members.end(), "900099") != members.end())
            return Fail("orphan still in online set after reconcile");
        if (!lease->SAdd(setk, "900098"))
            return Fail("md-orphan sadd");
        ISessionStore &sessions_44 = SessionStore::Instance();
        if (sessions_44.MarkDisconnected(900098, "gone", 1))
            return Fail("MarkDisconnected on missing session");
        members.clear();
        if (!lease->SMembers(setk, &members))
            return Fail("online-set smembers after md");
        if (std::find(members.begin(), members.end(), "900098") != members.end())
            return Fail("MarkDisconnected NOT_FOUND left online set member");
    }

    // 断线后宽限到期扫描：释放分线占位（集体下线只关 TCP 时不会走 Logout）
    {
        const uint64_t spid = 900077;
        game::LogoutReq slo;
        slo.set_player_id(spid);
        game::LogoutRsp slor;
        ISessionStore &sessions_43 = SessionStore::Instance();
        sessions_43.Logout(slo, &slor);
        IPlacementStore &placement_11 = PlacementStore::Instance();
            IPlacementStore &placement_10 = PlacementStore::Instance();
            ISessionStore &sessions_42 = SessionStore::Instance();
        if (!placement_11.Available() &&
            !placement_10.InitFromSessionPrefix(sessions_42.key_prefix()))
            return Fail("sweep placement init");
        IPlacementStore &placement_9 = PlacementStore::Instance();
        placement_9.SetLogicOwners({"gl-0", "gl-1"});
        game::LoginReq sl;
        sl.set_player_id(spid);
        sl.set_device_id("sweep-dev");
        sl.set_server_id(1);
        sl.set_kick_other_device(true);
        game::LoginRsp slr;
        ISessionStore &sessions_41 = SessionStore::Instance();
        if (!sessions_41.Login(sl, &slr) || !slr.ok())
            return Fail("sweep login");
        ResolveOrCreateInput pin;
        pin.realm_id = 1;
        pin.map_template_id = 10020077;
        pin.player_id = spid;
        pin.kind = "LINE";
        pin.soft_cap = 200;
        pin.hard_cap = 400;
        pin.max_lines = 8;
        pin.operation_id = "sweep-enter";
        ResolveOrCreateResult pout;
        IPlacementStore &placement_8 = PlacementStore::Instance();
        if (!placement_8.ResolveOrCreate(pin, &pout) || !pout.ok)
            return Fail("sweep reserve");
        IPlacementStore &placement_7 = PlacementStore::Instance();
        if (placement_7.Occupancy(pout.placement.map_instance_id) < 1)
            return Fail("sweep occ");
        ISessionStore &sessions_40 = SessionStore::Instance();
        if (!sessions_40.MarkDisconnected(spid, slr.token(), slr.generation()))
            return Fail("sweep mark");
        IRedisPool &redis_pool_2 = RedisPool::Instance();
        auto rlease = redis_pool_2.Acquire();
        if (!rlease)
            return Fail("sweep redis");
            ISessionStore &sessions_39 = SessionStore::Instance();
        const std::string skey =
            sessions_39.key_prefix() + "session:" + std::to_string(spid);
        std::vector<std::string> er;
        if (!rlease->Eval("redis.call('HSET', KEYS[1], 'disconnectDeadline', '1') return {'1'}", {skey},
                          {}, &er))
            return Fail("sweep deadline");
        ISessionStore &sessions_38 = SessionStore::Instance();
        const std::string gkey = sessions_38.key_prefix() + "session:grace";
        if (!rlease->Eval("redis.call('ZADD', KEYS[1], '1', ARGV[1]) return {'1'}", {gkey},
                          {std::to_string(spid)}, &er))
            return Fail("sweep zadd");
        rlease = RedisPool::Lease();
        ISessionStore &sessions_37 = SessionStore::Instance();
        if (sessions_37.ExpireDueDisconnected(16) < 1)
            return Fail("sweep expire count");
        IPlacementStore &placement_6 = PlacementStore::Instance();
        if (placement_6.Occupancy(pout.placement.map_instance_id) != 0)
            return Fail("sweep occ not released");
        ISessionStore &sessions_36 = SessionStore::Instance();
        sessions_36.Logout(slo, &slor);
    }

    // Gateway claim 消失后清幽灵 ONLINE + 分线占位（集群冷杀/Gateway 宕机）
    {
        const uint64_t gpid = 900078;
        game::LogoutReq glo;
        glo.set_player_id(gpid);
        game::LogoutRsp glor;
        ISessionStore &sessions_35 = SessionStore::Instance();
        sessions_35.Logout(glo, &glor);
        IPlacementStore &placement_5 = PlacementStore::Instance();
            IPlacementStore &placement_4 = PlacementStore::Instance();
            ISessionStore &sessions_34 = SessionStore::Instance();
        if (!placement_5.Available() &&
            !placement_4.InitFromSessionPrefix(sessions_34.key_prefix()))
            return Fail("gwclaim placement init");
        IPlacementStore &placement_3 = PlacementStore::Instance();
        placement_3.SetLogicOwners({"gl-0", "gl-1"});
        game::LoginReq gl;
        gl.set_player_id(gpid);
        gl.set_device_id("gwclaim-dev");
        gl.set_server_id(1);
        gl.set_kick_other_device(true);
        game::LoginRsp glr;
        ISessionStore &sessions_33 = SessionStore::Instance();
        if (!sessions_33.Login(gl, &glr) || !glr.ok())
            return Fail("gwclaim login");
        ISessionStore &sessions_32 = SessionStore::Instance();
        if (!sessions_32.BindConnection(gpid, glr.token(), "gw-test-orphan", 1))
            return Fail("gwclaim bind");
        ResolveOrCreateInput gpin;
        gpin.realm_id = 1;
        gpin.map_template_id = 10020078;
        gpin.player_id = gpid;
        gpin.kind = "LINE";
        gpin.soft_cap = 200;
        gpin.hard_cap = 400;
        gpin.max_lines = 8;
        gpin.operation_id = "gwclaim-enter";
        ResolveOrCreateResult gpout;
        IPlacementStore &placement_2 = PlacementStore::Instance();
        if (!placement_2.ResolveOrCreate(gpin, &gpout) || !gpout.ok)
            return Fail("gwclaim reserve");
        // 不写入 gw_claim，模拟 Gateway 已死
        size_t gw_expired = 0;
        ISessionStore &sessions_31 = SessionStore::Instance();
            ISessionStore &sessions_30 = SessionStore::Instance();
        for (int i = 0; i < 8 && sessions_31.IsPlayerOnline(gpid); ++i)
            gw_expired += sessions_30.ExpireOnlineMissingGatewayClaim(16);
        if (gw_expired < 1)
            return Fail("gwclaim expire count");
        ISessionStore &sessions_29 = SessionStore::Instance();
        if (sessions_29.IsPlayerOnline(gpid))
            return Fail("gwclaim still online");
        IPlacementStore &placement_1 = PlacementStore::Instance();
        if (placement_1.Occupancy(gpout.placement.map_instance_id) != 0)
            return Fail("gwclaim occ not released");
        ISessionStore &sessions_28 = SessionStore::Instance();
        sessions_28.Logout(glo, &glor);
    }

    {
        const uint64_t rpid = 900211;
        game::LoginReq rlogin;
        rlogin.set_player_id(rpid);
        rlogin.set_device_id("reconn-ttl");
        rlogin.set_server_id(1);
        game::LoginRsp rlr;
        ISessionStore &sessions_27 = SessionStore::Instance();
        if (!sessions_27.Login(rlogin, &rlr) || !rlr.ok())
            return Fail("prepare ttl login");
        ReconnectSessionInput rin;
        rin.player_id = rpid;
        rin.session_id = rlr.session_id();
        rin.reconnect_ticket = rlr.token();
        rin.operation_id = "op-prepare-ttl";
        AcquireSessionResult rout;
        ISessionStore &sessions_26 = SessionStore::Instance();
        if (!sessions_26.PrepareReconnect(rin, &rout) || !rout.ok)
            return Fail("prepare reconnect");
        SessionOpStatus st = SessionOpStatus::Done;
        ISessionStore &sessions_25 = SessionStore::Instance();
        if (!sessions_25.GetSessionOperation(rin.operation_id, &st, nullptr, nullptr) ||
            st != SessionOpStatus::Pending)
            return Fail("prepare still pending inside ttl");
        IRedisPool &redis_pool_1 = RedisPool::Instance();
        auto lease = redis_pool_1.Acquire();
        if (!lease)
            return Fail("prepare ttl redis");
            ISessionStore &sessions_24 = SessionStore::Instance();
        const std::string pkey =
            sessions_24.key_prefix() + "reconnect:pending:" + rin.operation_id;
        std::vector<std::string> er;
        if (!lease->Eval("return {redis.call('DEL', KEYS[1])}", {pkey}, {}, &er))
            return Fail("drop pending key");
        lease = RedisPool::Lease();
        st = SessionOpStatus::Pending;
        ISessionStore &sessions_23 = SessionStore::Instance();
        if (!sessions_23.GetSessionOperation(rin.operation_id, &st, nullptr, nullptr) ||
            st != SessionOpStatus::NotFound)
            return Fail("prepare missing after ttl");
        game::LogoutReq rlo;
        rlo.set_player_id(rpid);
        game::LogoutRsp rlor;
        ISessionStore &sessions_22 = SessionStore::Instance();
        sessions_22.Logout(rlo, &rlor);
    }

    for (uint64_t id : {pid, pid2, pid3, uint64_t{900004}, uint64_t{900088}, uint64_t{900099},
                        uint64_t{900077}, uint64_t{900078}, uint64_t{900211}}) {
        game::LogoutReq clo;
        clo.set_player_id(id);
        game::LogoutRsp cr;
        ISessionStore &sessions_21 = SessionStore::Instance();
        sessions_21.Logout(clo, &cr);
    }

    {
        const uint64_t owner = 910001;
        std::vector<uint64_t> blocked;
        ISessionStore &sessions_20 = SessionStore::Instance();
        if (sessions_20.ListBlockedIdsFromCache(owner, &blocked))
            return Fail("block cache should miss before fill");
        ISessionStore &sessions_19 = SessionStore::Instance();
        if (!sessions_19.ReplaceBlockCache(owner, {42, 43}))
            return Fail("replace block cache");
        ISessionStore &sessions_18 = SessionStore::Instance();
        if (!sessions_18.ListBlockedIdsFromCache(owner, &blocked) || blocked.size() != 2)
            return Fail("block cache hit");
        ISessionStore &sessions_17 = SessionStore::Instance();
        sessions_17.InvalidateBlockCache(owner);
        ISessionStore &sessions_16 = SessionStore::Instance();
        if (sessions_16.ListBlockedIdsFromCache(owner, &blocked))
            return Fail("block cache invalidated");
        ISessionStore &sessions_15 = SessionStore::Instance();
        if (!sessions_15.ReplaceFriendIdCache(owner, {}))
            return Fail("empty friend cache");
        std::vector<uint64_t> friends;
        ISessionStore &sessions_14 = SessionStore::Instance();
        if (!sessions_14.ListFriendIdsFromCache(owner, &friends) || !friends.empty())
            return Fail("empty friend cache sentinel");
        ISessionStore &sessions_13 = SessionStore::Instance();
        sessions_13.AddFriendIdCache(owner, 7);
        ISessionStore &sessions_12 = SessionStore::Instance();
        if (!sessions_12.ListFriendIdsFromCache(owner, &friends) || friends.size() != 1 ||
            friends[0] != 7)
            return Fail("incremental friend cache");
        ISessionStore &sessions_11 = SessionStore::Instance();
        sessions_11.RemoveFriendIdCache(owner, 7);
        ISessionStore &sessions_10 = SessionStore::Instance();
        if (!sessions_10.ListFriendIdsFromCache(owner, &friends) || !friends.empty())
            return Fail("friend cache empty after remove");
    }

    {
        ISessionStore &sessions_9 = SessionStore::Instance();
        sessions_9.SetLogicInstanceIds({"gl-0", "gl-1"});
        const uint64_t sid = 900311;
        game::LogoutReq clo;
        clo.set_player_id(sid);
        game::LogoutRsp cr;
        ISessionStore &sessions_8 = SessionStore::Instance();
        sessions_8.Logout(clo, &cr);
        AcquireSessionInput bad;
        AcquireSessionResult bout;
        ISessionStore &sessions_7 = SessionStore::Instance();
        const luna::base::Status bad_st = sessions_7.AcquireSessionStatus(bad, &bout);
        if (bad_st.ok() || bad_st.public_code != "INVALID_ARG" || bad_st.retryable ||
            bad_st.code != luna::base::StatusCode::kInternal || std::string(bad_st.module) != "session" ||
            bout.error_code != "INVALID_ARG")
            return Fail("AcquireSessionStatus invalid arg");
        AcquireSessionInput ok_in;
        ok_in.player_id = sid;
        ok_in.device_id = "status-dev";
        ok_in.server_id = 1;
        ok_in.kick_other_device = true;
        AcquireSessionResult aout;
        ISessionStore &sessions_6 = SessionStore::Instance();
        const luna::base::Status ok_st = sessions_6.AcquireSessionStatus(ok_in, &aout);
        if (!ok_st.ok() || !aout.ok || aout.fence_token.empty())
            return Fail("AcquireSessionStatus ok");
        game::CheckOnlineReq cq;
        cq.set_player_id(sid);
        game::CheckOnlineRsp crsp;
        ISessionStore &sessions_5 = SessionStore::Instance();
        if (!sessions_5.CheckOnline(cq, &crsp) || !crsp.ok() || !crsp.online() ||
            crsp.message() != "online")
            return Fail("CheckOnline while ONLINE");
        ISessionStore &sessions_4 = SessionStore::Instance();
        if (!sessions_4.MarkDisconnected(sid, aout.fence_token, aout.generation))
            return Fail("status mark disconnected");
        ISessionStore &sessions_3 = SessionStore::Instance();
        if (!sessions_3.CheckOnline(cq, &crsp) || !crsp.ok() || crsp.online() ||
            crsp.message() != "offline")
            return Fail("CheckOnline during grace is offline");
        game::ReconnectReq rq;
        rq.set_player_id(sid);
        rq.set_session_id(aout.session_id);
        rq.set_reconnect_ticket(aout.fence_token);
        game::ReconnectRsp rr;
        ISessionStore &sessions_2 = SessionStore::Instance();
        if (!sessions_2.Reconnect(rq, &rr) || !rr.ok())
            return Fail("status reconnect after check");
        ISessionStore &sessions_1 = SessionStore::Instance();
        sessions_1.Logout(clo, &cr);
    }

    std::printf("OK session_store_test login/replace/disconnect/reconnect/route/concurrent/idem\n");
    std::printf("PASS session_store_test\n");
    return 0;
}
