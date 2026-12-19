/**
 * @file archer_profession_test.cpp
 * @brief 弓箭手职业权威测试：选角持久化/校验、跨职业技能拦截、301~307全技能判定、1004鹰眼增益与到期、AOI同步
 */

#include "BuffRuntime.h"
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
#include <vector>

namespace {

game::GameResponse SelectHero(uint64_t pid, uint32_t hero_id, uint64_t seq) {
    game::GameRequest req;
    req.set_seq(seq);
    auto *sh = req.mutable_select_hero();
    sh->set_player_id(pid);
    sh->set_hero_id(hero_id);
    game::GameResponse rsp;
    GameLogic::Instance().Handle(req, &rsp);
    return rsp;
}

game::GameResponse Enter1002(uint64_t pid, uint64_t seq, uint64_t map_instance_id = 0) {
    game::GameRequest req;
    req.set_seq(seq);
    auto *em = req.mutable_enter_map();
    em->set_player_id(pid);
    em->set_realm_id(1);
    em->set_map_template_id(1002);
    em->set_map_instance_id(map_instance_id);
    game::GameResponse rsp;
    GameLogic::Instance().Handle(req, &rsp);
    return rsp;
}

game::GameResponse CastSkill(uint64_t pid, uint32_t skill_id, uint64_t target_id, float tx,
                             float tz, float yaw, uint64_t mid, uint64_t seq) {
    game::GameRequest req;
    req.set_seq(seq);
    auto *rs = req.mutable_release_skill();
    rs->set_player_id(pid);
    rs->set_skill_id(skill_id);
    rs->set_target_entity_id(target_id);
    rs->set_target_x(tx);
    rs->set_target_z(tz);
    rs->set_cast_yaw(yaw);
    rs->set_map_instance_id(mid);
    game::GameResponse rsp;
    GameLogic::Instance().Handle(req, &rsp);
    return rsp;
}

void TestHeroTableAndSelectValidation() {
    std::string err;
    ConfigTableCenter::Instance().ResetForTest();
    assert(ConfigTableCenter::Instance().LoadFromDir("config/tables", &err));
    const auto cfg = ConfigTableCenter::Instance().Current();
    assert(cfg->FindHero(0) && cfg->FindHero(0)->profession_id == 1);
    assert(cfg->FindHero(1) && cfg->FindHero(1)->profession_id == 1);
    assert(cfg->FindHero(2) && cfg->FindHero(2)->profession_id == 2);
    assert(cfg->FindHero(99) == nullptr);
    for (uint32_t sid = 301; sid <= 307; ++sid) {
        const auto *sk = cfg->FindSkill(sid);
        assert(sk != nullptr && sk->profession_id == 2);
    }
    assert(cfg->FindBuff(1004) != nullptr && cfg->FindBuff(1004)->kind == "STAT_BUFF");

    auto blocked = SelectHero(770001, 2, 0);
    assert(!blocked.ok() && blocked.select_hero().error_code() == "ERR_PROFESSION_LOCKED");
    GameLogic::Instance().AllowHeroSelectionForTest(true);
    // 非法 hero_id 必须拒绝
    auto bad = SelectHero(770001, 99, 1);
    assert(!bad.ok() && bad.select_hero().error_code() == "ERR_INVALID_HERO");

    // 正常选择弓箭手并幂等重复选择
    auto ok1 = SelectHero(770001, 2, 2);
    assert(ok1.ok() && ok1.select_hero().profile().hero_id() == 2 &&
           ok1.select_hero().profile().profession_id() == 2);
    auto ok2 = SelectHero(770001, 2, 3);
    assert(ok2.ok() && ok2.select_hero().message() == "idempotent");
    std::cout << "PASS: hero table & SelectHero validation\n";
}

void TestProfessionSkillAuthAndArcherSkills() {
    std::string err;
    ConfigTableCenter::Instance().ResetForTest();
    assert(ConfigTableCenter::Instance().LoadFromDir("config/tables", &err));
    assert(MapCatalog::Instance().EnsureDefault(&err));
    MapRuntime::Instance().ClearForTest();
    combat::CombatWorld::Instance().ResetForTest();
    combat::CombatWorld::Instance().SetDeterministicSeedForTest(123);

    const uint64_t warrior_pid = 770101;
    const uint64_t archer_pid = 770102;

    // 历史男勇者(默认 hero_id=0, profession_id=1)进图
    auto w_enter = Enter1002(warrior_pid, 1);
    assert(w_enter.ok() && w_enter.enter_map().self().hero_id() == 0 &&
           w_enter.enter_map().self().profession_id() == 1);
    const uint64_t mid = w_enter.enter_map().map_instance_id();

    // 战士禁止释放弓箭手技能 301
    auto w_bad = CastSkill(warrior_pid, 301, 0, 0, 0, 0, mid, 2);
    assert(!w_bad.ok() && w_bad.release_skill().error_code() == "ERR_SKILL_PROFESSION_MISMATCH");

    // 战士可正常释放 101
    auto w_ok = CastSkill(warrior_pid, 101, 0, 0, 0, 0, mid, 3);
    assert(w_ok.ok());

    // 玩家 2 选弓箭手并进图 -> 自身与观察者都能看到 hero_id=2, profession_id=2
    auto a_sel = SelectHero(archer_pid, 2, 1);
    assert(a_sel.ok());
    auto a_enter = Enter1002(archer_pid, 2, mid);
    assert(a_enter.ok() && a_enter.enter_map().self().hero_id() == 2 &&
           a_enter.enter_map().self().profession_id() == 2);

    // 弓箭手禁止释放剑士技能 101 & 未知技能 9999
    auto a_bad1 = CastSkill(archer_pid, 101, 0, 0, 0, 0, mid, 3);
    assert(!a_bad1.ok() && a_bad1.release_skill().error_code() == "ERR_SKILL_PROFESSION_MISMATCH");
    auto a_bad2 = CastSkill(archer_pid, 9999, 0, 0, 0, 0, mid, 4);
    assert(!a_bad2.ok() && a_bad2.release_skill().error_code() == "ERR_UNKNOWN_SKILL");

    // 在弓箭手正前方布置多只测试怪物以验证 301~307 全部几何与 Buff 语义
    const auto &pos = a_enter.enter_map().self().position();
    const auto cfg = ConfigTableCenter::Instance().Current();
    MonsterTableRow slime = *cfg->FindMonster(1001);
    slime.max_hp = 500;
    slime.defense = 0;

    // 沿 +Z 直线摆放 3 只怪物（5m, 12m, 20m）+ 1 只超距怪（35m）+ 1 只侧方 20° 怪（10m）
    const uint64_t m_near = combat::CombatWorld::Instance().SpawnMonsterForTest(
        mid, slime, pos.x(), pos.y(), pos.z() + 5.0f);
    const uint64_t m_mid = combat::CombatWorld::Instance().SpawnMonsterForTest(
        mid, slime, pos.x(), pos.y(), pos.z() + 12.0f);
    const uint64_t m_far = combat::CombatWorld::Instance().SpawnMonsterForTest(
        mid, slime, pos.x(), pos.y(), pos.z() + 20.0f);
    const uint64_t m_out = combat::CombatWorld::Instance().SpawnMonsterForTest(
        mid, slime, pos.x(), pos.y(), pos.z() + 35.0f);
    const uint64_t m_cone = combat::CombatWorld::Instance().SpawnMonsterForTest(
        mid, slime, pos.x() + 3.2f, pos.y(), pos.z() + 10.0f);

    std::vector<game::GameResponse> pushes;
    GameLogic::Instance().SetCombatPushObserverForTest(
        [&](uint64_t target_pid, const game::GameResponse &msg) {
            if (target_pid == archer_pid)
                pushes.push_back(msg);
        });

    // 301 普通射击：单体命中 m_near（绝不群伤）
    pushes.clear();
    auto r301 = CastSkill(archer_pid, 301, m_near, pos.x(), pos.z() + 5.0f, 0.0f, mid, 5);
    assert(r301.ok());
    int hits301 = 0;
    for (const auto &p : pushes) {
        if (p.has_combat_damage()) {
            assert(p.combat_damage().target_id() == m_near);
            ++hits301;
        }
    }
    assert(hits301 == 1);

    // 302 穿透箭（LINE）：直线穿透命中 m_near, m_mid, m_far，不命中 35m 超距怪与侧方怪
    pushes.clear();
    auto r302 = CastSkill(archer_pid, 302, m_near, pos.x(), pos.z() + 5.0f, 0.0f, mid, 6);
    assert(r302.ok());
    bool hit_near = false, hit_mid = false, hit_far = false, hit_out = false, hit_cone = false;
    for (const auto &p : pushes) {
        if (p.has_combat_damage()) {
            const uint64_t tid = p.combat_damage().target_id();
            if (tid == m_near) hit_near = true;
            if (tid == m_mid) hit_mid = true;
            if (tid == m_far) hit_far = true;
            if (tid == m_out) hit_out = true;
            if (tid == m_cone) hit_cone = true;
        }
    }
    assert(hit_near && hit_mid && hit_far && !hit_out && !hit_cone);

    // 303 多重箭（SECTOR 55°）：命中正前方及侧方扇形目标，且每个目标仅扣血 1 次
    pushes.clear();
    auto r303 = CastSkill(archer_pid, 303, 0, pos.x(), pos.z() + 10.0f, 0.0f, mid, 7);
    assert(r303.ok());
    int cone_hits = 0;
    for (const auto &p : pushes) {
        if (p.has_combat_damage() && p.combat_damage().target_id() == m_cone)
            ++cone_hits;
    }
    assert(cone_hits == 1);

    // 307 鹰眼（SELF_BUFF 1004）：不打怪、给自身施加 1004 Buff，随后 306 蓄力重箭享攻强加成
    // 此时 MP=68 -> 扣 18 剩 50
    pushes.clear();
    auto r307 = CastSkill(archer_pid, 307, 0, pos.x(), pos.z(), 0.0f, mid, 8);
    assert(r307.ok());
    bool applied_eagle = false;
    int dmg307 = 0;
    for (const auto &p : pushes) {
        if (p.has_combat_buff() && p.combat_buff().target_id() == archer_pid &&
            p.combat_buff().buff_id() == 1004 && p.combat_buff().active()) {
            applied_eagle = true;
        }
        if (p.has_combat_damage())
            ++dmg307;
    }
    assert(applied_eagle && dmg307 == 0);

    // 306 蓄力重箭：高伤穿透（target_limit=3），MP=50 -> 扣 20 剩 30
    pushes.clear();
    auto r306 = CastSkill(archer_pid, 306, m_near, pos.x(), pos.z() + 5.0f, 0.0f, mid, 9);
    assert(r306.ok());
    int hits306 = 0;
    for (const auto &p : pushes) {
        if (p.has_combat_damage()) {
            assert(p.combat_damage().damage() >= 35);  // 基础22 + 12*1.25 = 37（鹰眼+20%攻强）
            ++hits306;
        }
    }
    assert(hits306 == 3);

    // 304 箭雨（CIRCLE r=6m 以 pos.z+12 为中心）：命中 m_mid 与 m_cone，MP=30 -> 扣 22 剩 8
    pushes.clear();
    auto r304 = CastSkill(archer_pid, 304, 0, pos.x(), pos.z() + 12.0f, 0.0f, mid, 10);
    assert(r304.ok());
    bool volley_mid = false, volley_cone = false;
    for (const auto &p : pushes) {
        if (p.has_combat_damage()) {
            if (p.combat_damage().target_id() == m_mid) volley_mid = true;
            if (p.combat_damage().target_id() == m_cone) volley_cone = true;
        }
    }
    assert(volley_mid && volley_cone);

    // MP 不足拦截（当前仅剩 8 MP，305 需 15 MP -> ERR_NOT_ENOUGH_MP）
    auto r305_oom = CastSkill(archer_pid, 305, m_near, pos.x(), pos.z() + 5.0f, 0.0f, mid, 11);
    assert(!r305_oom.ok() && r305_oom.release_skill().error_code() == "ERR_NOT_ENOUGH_MP");

    // 冷却拦截（301 尚在 650ms CD 内 -> ERR_SKILL_COOLDOWN）
    auto r301_cd = CastSkill(archer_pid, 301, m_near, pos.x(), pos.z() + 5.0f, 0.0f, mid, 110);
    assert(!r301_cd.ok() && r301_cd.release_skill().error_code() == "ERR_SKILL_COOLDOWN");

    // 复活回满蓝后验证 305 冰霜箭命中并施加 1001 减速 Buff
    {
        game::RespawnReq rreq;
        rreq.set_player_id(archer_pid);
        rreq.set_map_instance_id(mid);
        rreq.set_operation_id("archer_test_refill_mp");
        game::GameResponse rrsp;
        assert(GameLogic::Instance().HandleRespawnForTest(rreq, &rrsp) && rrsp.ok());
        // 复活会把玩家带回出生点，使用新出生点前方的怪物测试 305 冰霜箭
        const auto &rpos = rrsp.respawn().self().position();
        const uint64_t m_frost = combat::CombatWorld::Instance().SpawnMonsterForTest(
            mid, slime, rpos.x(), rpos.y(), rpos.z() + 6.0f);
        pushes.clear();
        auto r305 = CastSkill(archer_pid, 305, m_frost, rpos.x(), rpos.z() + 6.0f, 0.0f, mid, 111);
        assert(r305.ok());
        bool applied_slow = false;
        for (const auto &p : pushes) {
            if (p.has_combat_buff() && p.combat_buff().target_id() == m_frost &&
                p.combat_buff().buff_id() == 1001 && p.combat_buff().active()) {
                applied_slow = true;
            }
        }
        assert(applied_slow);
    }

    // 战斗中切职必须被 ERR_IN_COMBAT 拦截
    auto in_combat_sw = SelectHero(archer_pid, 0, 12);
    assert(!in_combat_sw.ok() && in_combat_sw.select_hero().error_code() == "ERR_IN_COMBAT");

    // 死亡态必须拒绝施法与切职
    GameLogic::Instance().SetLifeStateForTest(archer_pid, 0, "DEAD");
    auto dead_cast = CastSkill(archer_pid, 301, m_near, pos.x(), pos.z() + 5.0f, 0.0f, mid, 13);
    assert(!dead_cast.ok() && dead_cast.release_skill().error_code() == "ERR_PLAYER_DEAD");
    auto dead_sw = SelectHero(archer_pid, 0, 14);
    assert(!dead_sw.ok() && dead_sw.select_hero().error_code() == "ERR_PLAYER_DEAD");

    // 验证 BuffRuntime STAT_BUFF 到期失效 & STUN 检测
    {
        std::vector<combat::ActiveBuff> buffs;
        const auto *eagle = cfg->FindBuff(1004);
        combat::BuffRuntime::ApplyOrRefresh(&buffs, *eagle, archer_pid, combat::EntityKind::Player, 1000);
        combat::CombatStats st;
        st.attack = 100;
        st.crit_chance = 0.10f;
        combat::BuffRuntime::ApplyCombatStatBuffs(buffs, &st);
        assert(st.attack == 120);
        assert(std::fabs(st.crit_chance - 0.30f) < 1e-4f);
        std::vector<uint32_t> expired;
        combat::BuffRuntime::Tick(&buffs, 9500, nullptr, &expired);
        assert(expired.size() == 1 && expired[0] == 1004 && buffs.empty());

        BuffTableRow stun_tpl;
        stun_tpl.buff_id = 1999;
        stun_tpl.name = "Stun";
        stun_tpl.kind = "STUN";
        stun_tpl.duration_ms = 2000;
        combat::BuffRuntime::ApplyOrRefresh(&buffs, stun_tpl, 1, combat::EntityKind::Monster, 10000);
        assert(combat::BuffRuntime::HasStun(buffs));
    }

    // 验证 MapRuntime::UpdateEntityIdentity 给观察者产出 op=1 ENTER
    {
        AoiPushBatch id_pushes;
        assert(MapRuntime::Instance().UpdateEntityIdentity(archer_pid, 1, 1, &id_pushes));
        assert(!id_pushes.events.empty());
        assert(id_pushes.events[0].op == 1 && id_pushes.events[0].snapshot.hero_id == 1 &&
               id_pushes.events[0].snapshot.profession_id == 1);
    }

    GameLogic::Instance().SetCombatPushObserverForTest(nullptr);
    std::cout << "PASS: profession auth, Archer 301-307 skills, EagleEye STAT_BUFF, AOI identity\n";
}

}  // namespace

int main() {
    ConnectionPool::ForbidInit("archer_profession_test unit isolation");
    TestHeroTableAndSelectValidation();
    TestProfessionSkillAuthAndArcherSkills();
    std::cout << "archer_profession_test PASS\n";
    return 0;
}
