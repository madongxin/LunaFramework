/**
 * @file combat_calculator_test.cpp
 * @brief CombatCalculator 伤害公式/几何命中判定与 BuffRuntime 护盾/减速/DOT 单测
 */

#include "BuffRuntime.h"
#include "CombatCalculator.h"

#include <cassert>
#include <cmath>
#include <iostream>
#include <vector>

using namespace combat;

namespace {

void TestDamageFormula() {
    CombatStats caster;
    caster.attack = 10;
    caster.spell_power = 10;
    caster.crit_chance = 0.25f;
    caster.crit_damage = 1.5f;

    CombatStats target;
    target.defense = 50;           // 50 / (50 + 50) = 50% 物理减伤
    target.magic_resistance = 0;   // 0% 法术减伤

    SkillTableRow phys;
    phys.skill_id = 101;
    phys.damage_type = "PHYSICAL";
    phys.base_damage = 8;
    phys.power_scale = 1.2f;  // raw = 8 + 12 = 20

    // 非暴击：20 * 0.5 = 10
    const auto r1 = CombatCalculator::ComputeDamage(caster, target, phys, 0.50f);
    assert(!r1.is_crit);
    assert(r1.final_damage == 10);

    // 暴击：20 * 0.5 * 1.5 = 15
    const auto r2 = CombatCalculator::ComputeDamage(caster, target, phys, 0.10f);
    assert(r2.is_crit);
    assert(r2.final_damage == 15);

    SkillTableRow magic;
    magic.skill_id = 102;
    magic.damage_type = "MAGICAL";
    magic.base_damage = 18;
    magic.power_scale = 1.8f;  // raw = 18 + 18 = 36

    const auto r3 = CombatCalculator::ComputeDamage(caster, target, magic, 0.99f);
    assert(!r3.is_crit);
    assert(r3.final_damage == 36);

    // 极高防御仍保底 1 点伤害
    target.defense = 100000;
    const auto r4 = CombatCalculator::ComputeDamage(caster, target, phys, 0.99f);
    assert(r4.final_damage == 1);

    std::cout << "PASS: CombatCalculator::ComputeDamage\n";
}

void TestGeometryHitChecks() {
    // Unity yaw=0 朝向 +Z
    assert(CombatCalculator::InSectorXz(0.f, 0.f, 0.f, 3.5f, 120.f, 0.f, 3.0f));
    assert(!CombatCalculator::InSectorXz(0.f, 0.f, 0.f, 3.5f, 120.f, 0.f, -2.0f));
    assert(!CombatCalculator::InSectorXz(0.f, 0.f, 0.f, 3.5f, 120.f, 0.f, 4.0f));

    // yaw=90 朝向 +X
    assert(CombatCalculator::InSectorXz(0.f, 0.f, 90.f, 3.5f, 120.f, 3.0f, 0.f));
    assert(!CombatCalculator::InSectorXz(0.f, 0.f, 90.f, 3.5f, 120.f, -3.0f, 0.f));

    // 贴身 <= 0.6m 任意朝向均判命中
    assert(CombatCalculator::InSectorXz(0.f, 0.f, 0.f, 3.5f, 90.f, 0.f, -0.4f));

    // PROJECTILE 超出射程自动截断到 max_range
    SkillTableRow fb;
    fb.target_type = "PROJECTILE";
    fb.range = 10.f;
    fb.radius = 2.f;
    // 玩家在 (0,0) 瞄准 (0,50)，落点被截断至 (0,10)，爆炸半径 2m → 命中落点 (0,11) 与沿线 (0,5)，不命中侧面 (4,5) 与超距 (0,20)
    assert(CombatCalculator::SkillHitsTarget(fb, 0.f, 0.f, 0.f, 0.f, 50.f, 0, 1001, 0.f, 11.f));
    assert(CombatCalculator::SkillHitsTarget(fb, 0.f, 0.f, 0.f, 0.f, 50.f, 0, 1001, 0.f, 5.f));
    assert(!CombatCalculator::SkillHitsTarget(fb, 0.f, 0.f, 0.f, 0.f, 50.f, 0, 1001, 4.f, 5.f));
    assert(!CombatCalculator::SkillHitsTarget(fb, 0.f, 0.f, 0.f, 0.f, 50.f, 0, 1001, 0.f, 20.f));

    // SELF_AOE 360°
    SkillTableRow ww;
    ww.target_type = "SELF_AOE";
    ww.range = 4.5f;
    ww.radius = 4.5f;
    assert(CombatCalculator::SkillHitsTarget(ww, 0.f, 0.f, 0.f, 0.f, 0.f, 0, 1001, -3.f, -3.f));
    assert(!CombatCalculator::SkillHitsTarget(ww, 0.f, 0.f, 0.f, 0.f, 0.f, 0, 1001, 4.f, 4.f));

    std::cout << "PASS: CombatCalculator geometry\n";
}

void TestBuffRuntime() {
    std::vector<ActiveBuff> buffs;

    BuffTableRow slow;
    slow.buff_id = 1001;
    slow.name = "FrostSlow";
    slow.kind = "MOVE_SPEED_MOD";
    slow.duration_ms = 3000;
    slow.value = -0.30f;

    int64_t exp1 = 0;
    BuffRuntime::ApplyOrRefresh(&buffs, slow, 1, EntityKind::Player, 1000, &exp1);
    assert(exp1 == 4000);
    assert(buffs.size() == 1);
    assert(std::fabs(BuffRuntime::MoveSpeedMultiplier(buffs) - 0.70f) < 1e-4f);

    // 刷新不叠层，重置到期时间
    int64_t exp2 = 0;
    BuffRuntime::ApplyOrRefresh(&buffs, slow, 1, EntityKind::Player, 2500, &exp2);
    assert(exp2 == 5500);
    assert(buffs.size() == 1);

    // 护盾吸收与击破移除
    BuffTableRow shield;
    shield.buff_id = 1003;
    shield.name = "HolyShield";
    shield.kind = "SHIELD";
    shield.duration_ms = 6000;
    shield.value = 35.0f;
    BuffRuntime::ApplyOrRefresh(&buffs, shield, 1, EntityKind::Player, 2500);

    int32_t absorbed = 0;
    std::vector<uint32_t> depleted;
    const int32_t remain1 = BuffRuntime::AbsorbShield(&buffs, 20, &absorbed, &depleted);
    assert(remain1 == 0 && absorbed == 20 && depleted.empty());

    const int32_t remain2 = BuffRuntime::AbsorbShield(&buffs, 25, &absorbed, &depleted);
    assert(remain2 == 10 && absorbed == 15);
    assert(depleted.size() == 1 && depleted[0] == 1003);

    // DOT 周期触发与到期清理
    BuffTableRow burn;
    burn.buff_id = 1002;
    burn.name = "Burn";
    burn.kind = "DOT";
    burn.duration_ms = 3000;
    burn.tick_interval_ms = 1000;
    burn.value = 6.0f;
    burn.damage_type = "MAGICAL";
    BuffRuntime::ApplyOrRefresh(&buffs, burn, 77, EntityKind::Player, 3000);

    std::vector<BuffDotTick> dots;
    std::vector<uint32_t> expired;
    BuffRuntime::Tick(&buffs, 5200, &dots, &expired);
    assert(dots.size() == 2);  // t=4000, t=5000
    assert(dots[0].caster_id == 77 && std::fabs(dots[0].raw_damage - 6.0f) < 1e-4f);
    assert(expired.empty());

    dots.clear();
    std::vector<RemovedBuff> removed;
    BuffRuntime::Tick(&buffs, 6100, &dots, &expired, &removed);
    assert(removed.size() == 2 && removed.back().caster_player == 77);
    CombatBuffEvent ev;
    ev.monster_x = 100;
    ev.monster_z = 50;
    ev.caster_player = removed.back().caster_player;
    assert(ev.VisibleTo(1, 103, 54, 25));
    assert(!ev.VisibleTo(2, 104, 54, 25));
    assert(ev.VisibleTo(77, 0, 0, 25));
    assert(dots.size() == 1);  // t=6000
    assert(expired.size() == 2);  // slow(5500) + burn(6000)
    assert(buffs.empty());

    std::cout << "PASS: BuffRuntime\n";
}

}  // namespace

int main() {
    TestDamageFormula();
    TestGeometryHitChecks();
    TestBuffRuntime();
    std::cout << "combat_calculator_test PASS\n";
    return 0;
}
