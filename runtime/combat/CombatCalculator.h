#pragma once

/**
 * @file CombatCalculator.h
 * @brief 伤害/减伤/暴击计算与 XZ 平面几何命中判定（纯函数，无状态）
 */

#include "CombatTypes.h"
#include "ConfigTableCenter.h"

#include <cstdint>

namespace combat {

class CombatCalculator {
public:
    /**
     * 统一伤害与减伤公式：
     *   raw        = base_damage + power * power_scale
     *   mitigation = resist / (resist + 50.0)
     *   damage     = max(1, round(raw * (1 - mitigation) * crit_mult))
     * @param rng_01 [0, 1) 随机数；小于 caster.crit_chance 时暴击
     */
    static DamageCalcResult ComputeDamage(const CombatStats &caster, const CombatStats &target,
                                          const SkillTableRow &skill, float rng_01);

    /** DOT 或固定法术/物理伤害减伤计算（不暴击）。 */
    static int32_t ComputeFlatMitigatedDamage(float raw_damage, const std::string &damage_type,
                                              const CombatStats &target);

    static float DistSqXz(float x1, float z1, float x2, float z2);
    static float DistXz(float x1, float z1, float x2, float z2);
    static float NormalizeYawDeg(float yaw_deg);
    static bool InCircleXz(float cx, float cz, float radius, float px, float pz);

    /**
     * 扇形命中判定（对齐 Unity 坐标系：yaw=0 朝向 +Z，yaw=90 朝向 +X）。
     * 极近距离（<= 0.6m）视为贴身必中，避免近战穿模挥空。
     */
    static bool InSectorXz(float ox, float oz, float yaw_deg, float radius, float angle_deg,
                           float px, float pz);

    /** 根据技能 target_type 统一判定候选目标是否命中。 */
    static bool SkillHitsTarget(const SkillTableRow &skill, float ox, float oz, float yaw_deg,
                                float tx, float tz, uint64_t target_entity_id, uint64_t cand_id,
                                float cand_x, float cand_z);

    /** 计算实际生效的目标点（PROJECTILE/CIRCLE 受 skill.range 限制）。 */
    static void ClampTargetPointXz(float ox, float oz, float tx, float tz, float max_range,
                                   float *out_x, float *out_z);
};

}  // namespace combat
