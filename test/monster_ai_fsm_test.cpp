/**
 * @file monster_ai_fsm_test.cpp
 * @brief M3 怪物 AI 状态机专项单测：警戒追击、近战反击、仇恨切换、脱战免疫回血、Boss 红圈躲避/命中+灼烧、障碍校验与玩家死亡复活
 */

#include "CombatCalculator.h"
#include "CombatWorld.h"
#include "ConfigTableCenter.h"
#include "ConnectionPool.h"
#include "GameLogic.h"
#include "MapCatalog.h"
#include "MapRuntime.h"

#include <cassert>
#include <cmath>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>

using namespace combat;

namespace {

PlayerCombatView MakePlayer(uint64_t pid, float x, float z, int32_t hp = 100) {
    PlayerCombatView p;
    p.player_id = pid;
    p.x = x;
    p.z = z;
    p.stats.hp = hp;
    p.stats.max_hp = 100;
    p.stats.mp = 100;
    p.stats.max_mp = 100;
    p.stats.attack = 15;
    p.stats.spell_power = 20;
    p.stats.defense = 5;
    p.stats.magic_resistance = 5;
    p.stats.crit_chance = 0.0f;
    p.stats.crit_damage = 1.5f;
    p.stats.alive = (hp > 0);
    return p;
}

void TestAggroChaseAttackAndThreatSwitch(const std::shared_ptr<const ConfigTableSnapshot> &cfg) {
    auto &world = CombatWorld::Instance();
    world.ResetForTest();
    world.SetDeterministicSeedForTest(100);

    const uint64_t mid = 5001;
    const MonsterTableRow *slime = cfg->FindMonster(1001);
    assert(slime != nullptr);
    const uint64_t monster_id = world.SpawnMonsterForTest(mid, *slime, 0.0f, 0.0f, 0.0f);

    // 1) 玩家 1 进入警戒半径（6m < 8m）→ 怪物切入 CHASE 并朝玩家移动
    PlayerCombatView p1 = MakePlayer(101, 0.0f, 6.0f);
    int64_t now = 1000;
    bool moved_toward_p1 = false;
    bool attacked_p1 = false;
    for (int step = 0; step < 12; ++step) {
        now += 200;
        std::unordered_map<uint64_t, std::vector<PlayerCombatView>> players{{mid, {p1}}};
        std::vector<CombatTickOutput> outs;
        world.Tick(now, players, cfg, &outs);
        for (const auto &o : outs) {
            for (const auto &aev : o.monster_aoi) {
                if (aev.snapshot.monster_id == monster_id && aev.op == 2 && aev.snapshot.z > 0.5f)
                    moved_toward_p1 = true;
            }
            for (const auto &d : o.player_hp_deltas) {
                if (d.player_id == 101 && d.new_hp < p1.stats.hp) {
                    p1.stats.hp = d.new_hp;
                    attacked_p1 = true;
                }
            }
        }
    }
    assert(moved_toward_p1);
    assert(attacked_p1);
    assert(p1.stats.hp < 100);

    // 2) 玩家 2 从反方向施放火球术制造高仇恨 → 怪物立刻切目标追击玩家 2
    PlayerCombatView p2 = MakePlayer(102, 0.0f, -6.0f);
    SkillCastInput fb;
    fb.map_instance_id = mid;
    fb.player_id = 102;
    fb.skill_id = 102;
    fb.target_entity_id = monster_id;
    fb.origin_x = p2.x;
    fb.origin_z = p2.z;
    fb.yaw_deg = 0.0f;
    fb.now_ms = now;
    CombatTickOutput cast_out;
    std::string err;
    int32_t cd = 0;
    assert(world.CastPlayerSkill(fb, &p2.stats, cfg, &cast_out, &err, &cd));
    assert(!cast_out.damages.empty());

    now += 200;
    std::unordered_map<uint64_t, std::vector<PlayerCombatView>> two_players{{mid, {p1, p2}}};
    std::vector<CombatTickOutput> outs2;
    world.Tick(now, two_players, cfg, &outs2);

    MonsterAiState ai_state = MonsterAiState::IdlePatrol;
    MonsterSnapshot snap;
    uint64_t target_pid = 0;
    assert(world.InspectMonsterForTest(mid, monster_id, &ai_state, &snap, &target_pid));
    assert(target_pid == 102);
    assert(ai_state == MonsterAiState::Chase);
    std::cout << "PASS: Aggro, Chase, Melee Attack & Threat Switch\n";
}

void TestLeashReturnImmunityAndFullHeal(const std::shared_ptr<const ConfigTableSnapshot> &cfg) {
    auto &world = CombatWorld::Instance();
    world.ResetForTest();
    world.SetDeterministicSeedForTest(200);

    const uint64_t mid = 5002;
    MonsterTableRow grunt = *cfg->FindMonster(1001);
    grunt.aggro_radius = 8.0f;
    grunt.leash_radius = 10.0f;
    grunt.move_speed = 6.0f;
    const uint64_t monster_id = world.SpawnMonsterForTest(mid, grunt, 0.0f, 0.0f, 0.0f);

    // 玩家站在 (0, 5) 先打怪物一刀扣血，再逐步拉远超出 leash_radius=10m
    PlayerCombatView p1 = MakePlayer(201, 0.0f, 5.0f);
    int64_t now = 2000;
    SkillCastInput fb;
    fb.map_instance_id = mid;
    fb.player_id = 201;
    fb.skill_id = 102;
    fb.target_entity_id = monster_id;
    fb.origin_x = p1.x;
    fb.origin_z = p1.z;
    fb.now_ms = now;
    CombatTickOutput cast_out;
    assert(world.CastPlayerSkill(fb, &p1.stats, cfg, &cast_out, nullptr, nullptr));

    MonsterAiState st = MonsterAiState::IdlePatrol;
    MonsterSnapshot snap;
    assert(world.InspectMonsterForTest(mid, monster_id, &st, &snap));
    assert(snap.hp < snap.max_hp);

    // 把玩家移到 (0, 25)，持续推进直到怪物冲出 leash_radius=10m 进入 RETURN
    p1.z = 25.0f;
    bool entered_return = false;
    for (int i = 0; i < 20; ++i) {
        now += 200;
        std::unordered_map<uint64_t, std::vector<PlayerCombatView>> players{{mid, {p1}}};
        std::vector<CombatTickOutput> outs;
        world.Tick(now, players, cfg, &outs);
        assert(world.InspectMonsterForTest(mid, monster_id, &st, &snap));
        if (st == MonsterAiState::Return) {
            entered_return = true;
            break;
        }
    }
    assert(entered_return);

    // RETURN 期间免疫玩家伤害
    CombatTickOutput immune_out;
    p1.x = snap.x;
    p1.z = snap.z;
    fb.origin_x = p1.x;
    fb.origin_z = p1.z;
    fb.now_ms = now;
    assert(world.CastPlayerSkill(fb, &p1.stats, cfg, &immune_out, nullptr, nullptr));
    assert(immune_out.damages.empty());

    // 继续推进直至回到出生点：恢复满血并切回 IDLE_PATROL
    bool returned_home = false;
    for (int i = 0; i < 20; ++i) {
        now += 200;
        std::unordered_map<uint64_t, std::vector<PlayerCombatView>> players{{mid, {p1}}};
        std::vector<CombatTickOutput> outs;
        world.Tick(now, players, cfg, &outs);
        assert(world.InspectMonsterForTest(mid, monster_id, &st, &snap));
        if (st == MonsterAiState::IdlePatrol && snap.hp == snap.max_hp &&
            CombatCalculator::DistXz(snap.x, snap.z, 0.0f, 0.0f) < 1.0f) {
            returned_home = true;
            break;
        }
    }
    assert(returned_home);
    std::cout << "PASS: Leash Return immunity & full-HP reset\n";
}

void TestBossTelegraphDodgeHitAndBurnDot(const std::shared_ptr<const ConfigTableSnapshot> &cfg) {
    auto &world = CombatWorld::Instance();
    world.ResetForTest();
    world.SetDeterministicSeedForTest(300);

    const uint64_t mid = 5003;
    const MonsterTableRow *boss = cfg->FindMonster(2001);
    assert(boss != nullptr);
    const uint64_t boss_id = world.SpawnMonsterForTest(mid, *boss, 0.0f, 0.0f, 0.0f);

    // 玩家 A（会跑出红圈躲避）与玩家 B（留在红圈吃伤害+灼烧）同在 Boss 警戒圈内
    PlayerCombatView pA = MakePlayer(301, 0.0f, 5.0f, 100);
    PlayerCombatView pB = MakePlayer(302, 0.5f, 5.0f, 100);

    int64_t now = 5000;
    std::vector<CombatTickOutput> outs;
    std::unordered_map<uint64_t, std::vector<PlayerCombatView>> players{{mid, {pA, pB}}};
    world.Tick(now, players, cfg, &outs);

    bool saw_telegraph = false;
    int64_t trigger_at = 0;
    for (const auto &o : outs) {
        for (const auto &tg : o.telegraphs) {
            if (tg.caster_id == boss_id && tg.skill_id == 2001) {
                saw_telegraph = true;
                trigger_at = tg.trigger_at_ms;
                assert(std::fabs(tg.radius - 4.5f) < 0.01f);
                assert(trigger_at == now + 1500);
            }
        }
    }
    assert(saw_telegraph);

    MonsterAiState boss_st = MonsterAiState::IdlePatrol;
    assert(world.InspectMonsterForTest(mid, boss_id, &boss_st, nullptr));
    assert(boss_st == MonsterAiState::CastTelegraph);

    // 玩家 A 跑出红圈（距圆心 15m > 4.5m），玩家 B 原地不动
    pA.z = 20.0f;
    now = trigger_at;
    outs.clear();
    players[mid] = {pA, pB};
    world.Tick(now, players, cfg, &outs);

    bool pA_hit = false;
    bool pB_hit = false;
    bool pB_burn_applied = false;
    for (const auto &o : outs) {
        for (const auto &d : o.damages) {
            if (d.target_id == 301)
                pA_hit = true;
            if (d.target_id == 302 && d.skill_id == 2001) {
                pB_hit = true;
                assert(d.damage > 20);
                pB.stats.hp = d.target_hp;
            }
        }
        for (const auto &b : o.buffs) {
            if (b.target_id == 302 && b.target_kind == EntityKind::Player && b.buff_id == 1002 &&
                b.active) {
                pB_burn_applied = true;
            }
        }
    }
    assert(!pA_hit);
    assert(pB_hit);
    assert(pB_burn_applied);

    // 推进 1100ms 触发玩家 B 身上的 Burn DOT 周期伤害
    const int32_t hp_before_dot = pB.stats.hp;
    now += 1100;
    outs.clear();
    players[mid] = {pA, pB};
    world.Tick(now, players, cfg, &outs);

    bool saw_dot_damage = false;
    for (const auto &o : outs) {
        for (const auto &d : o.damages) {
            if (d.target_id == 302 && d.skill_id == 1002 && d.damage > 0) {
                saw_dot_damage = true;
                assert(d.target_hp < hp_before_dot);
            }
        }
    }
    assert(saw_dot_damage);
    std::cout << "PASS: Boss FlameShock telegraph dodge/hit & Burn DOT\n";
}

void TestWallCollisionAndGameLogicDeathRespawn(
    const std::shared_ptr<const ConfigTableSnapshot> &cfg) {
    // 1) 校验 MoveTowardWalkable 绝不踏入 map_1001.json 不可行走格子
    auto map1001 = MapCatalog::Instance().Get(1001);
    assert(map1001 != nullptr);
    const auto &sp = map1001->default_spawn().position;

    auto &world = CombatWorld::Instance();
    world.ResetForTest();
    const uint64_t mid_wall = 5004;
    const MonsterTableRow *slime = cfg->FindMonster(1001);
    const uint64_t wmid =
        world.SpawnMonsterForTest(mid_wall, *slime, sp.x, sp.y, sp.z, 0.0f, map1001);
    // 玩家故意放进地图外不可行走区域 (-93, -41)，怪物尝试追击但必须始终留在可行走格内
    PlayerCombatView far_p = MakePlayer(401, -93.0f, -41.0f);
    // 先把怪物拉仇恨
    SkillCastInput pull;
    pull.map_instance_id = mid_wall;
    pull.player_id = 401;
    pull.skill_id = 102;
    pull.target_entity_id = wmid;
    pull.origin_x = sp.x + 1.0f;
    pull.origin_z = sp.z;
    pull.now_ms = 1000;
    CombatTickOutput pull_out;
    assert(world.CastPlayerSkill(pull, &far_p.stats, cfg, &pull_out, nullptr, nullptr));

    for (int i = 1; i <= 15; ++i) {
        std::unordered_map<uint64_t, std::vector<PlayerCombatView>> ps{{mid_wall, {far_p}}};
        std::vector<CombatTickOutput> outs;
        world.Tick(1000 + i * 200, ps, cfg, &outs);
        MonsterSnapshot ms;
        assert(world.InspectMonsterForTest(mid_wall, wmid, nullptr, &ms));
        assert(map1001->IsWalkable(ms.x, ms.z));
    }
    std::cout << "PASS: Monster movement respects MapStaticData walkable grid\n";

    // 2) 端到端 GameLogic::TickCombat() 击杀残血玩家 → DEAD 态拦截 → Respawn 复活清空仇恨
    MapRuntime::Instance().ClearForTest();
    world.ResetForTest();
    const uint64_t pid = 992001;
    game::GameRequest enter;
    enter.set_seq(1);
    enter.mutable_enter_map()->set_player_id(pid);
    enter.mutable_enter_map()->set_realm_id(1);
    enter.mutable_enter_map()->set_map_template_id(2102);
    game::GameResponse enter_rsp;
    assert(GameLogic::Instance().Handle(enter, &enter_rsp));
    assert(enter_rsp.ok());
    const uint64_t mid = enter_rsp.enter_map().map_instance_id();
    const auto &ppos = enter_rsp.enter_map().self().position();

    // 玩家置残血 5 HP，在身旁 1m 放 1 只怪物，调用 GameLogic::TickCombat()
    GameLogic::Instance().SetLifeStateForTest(pid, 5, "ALIVE");
    world.SpawnMonsterForTest(mid, *slime, ppos.x() + 1.0f, ppos.y(), ppos.z());

    GameLogic::Instance().TickCombat();

    game::PlayerAttributes attrs;
    assert(GameLogic::Instance().GetPlayerAttributes(pid, &attrs));
    assert(attrs.hp() == 0);
    assert(attrs.life_state() == "DEAD");

    // 死亡后施法被拒绝 ERR_PLAYER_DEAD
    game::GameRequest cast;
    cast.set_seq(2);
    cast.mutable_release_skill()->set_player_id(pid);
    cast.mutable_release_skill()->set_skill_id(101);
    game::GameResponse cast_rsp;
    assert(!GameLogic::Instance().Handle(cast, &cast_rsp));
    assert(cast_rsp.release_skill().error_code() == "ERR_PLAYER_DEAD");

    // 复活后满血满蓝且恢复 ALIVE
    game::RespawnReq rreq;
    rreq.set_player_id(pid);
    rreq.set_map_instance_id(mid);
    rreq.set_operation_id("m3-respawn-1");
    game::GameResponse rrsp;
    rrsp.set_seq(3);
    assert(GameLogic::Instance().HandleRespawnForTest(rreq, &rrsp));
    assert(rrsp.ok() && rrsp.respawn().life_state() == "ALIVE");

    assert(GameLogic::Instance().GetPlayerAttributes(pid, &attrs));
    assert(attrs.hp() == attrs.max_hp());
    assert(attrs.life_state() == "ALIVE");

    world.ResetForTest();
    MapRuntime::Instance().ClearForTest();
    std::cout << "PASS: GameLogic::TickCombat player kill -> DEAD block -> Respawn recovery\n";
}

}  // namespace

int main() {
    ConnectionPool::ForbidInit("monster_ai_fsm_test unit isolation");
    std::string err;
    ConfigTableCenter::Instance().ResetForTest();
    assert(ConfigTableCenter::Instance().LoadFromDir("config/tables", &err));
    assert(MapCatalog::Instance().EnsureDefault(&err));
    const auto cfg = ConfigTableCenter::Instance().Current();

    TestAggroChaseAttackAndThreatSwitch(cfg);
    TestLeashReturnImmunityAndFullHeal(cfg);
    TestBossTelegraphDodgeHitAndBurnDot(cfg);
    TestWallCollisionAndGameLogicDeathRespawn(cfg);

    ConfigTableCenter::Instance().ResetForTest();
    std::cout << "monster_ai_fsm_test PASS\n";
    return 0;
}
