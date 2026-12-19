/**
 * @file CombatCalculator.cpp
 * @brief 权威伤害公式与 XZ 几何命中判定实现
 */

#include "CombatCalculator.h"

#include <algorithm>
#include <cmath>

namespace combat {

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kPointBlankMeters = 0.6f;

}  // namespace

DamageCalcResult CombatCalculator::ComputeDamage(const CombatStats &caster,
                                                 const CombatStats &target,
                                                 const SkillTableRow &skill, float rng_01) {
    DamageCalcResult res;
    const bool is_physical = (skill.damage_type != "MAGICAL");
    const float power =
        static_cast<float>(is_physical ? std::max(0, caster.attack) : std::max(0, caster.spell_power));
    const float resist = static_cast<float>(
        is_physical ? std::max(0, target.defense) : std::max(0, target.magic_resistance));
    const float base = static_cast<float>(std::max(0, skill.base_damage));
    const float scale = std::max(0.0f, skill.power_scale);
    const float raw = base + power * scale;
    if (raw <= 0.0f) {
        res.final_damage = 0;
        return res;
    }

    const float mitigation = resist / (resist + 50.0f);
    const float crit_chance = std::max(0.0f, std::min(1.0f, caster.crit_chance));
    const float crit_dmg = caster.crit_damage > 1.0f ? caster.crit_damage : 1.0f;
    res.is_crit = (rng_01 >= 0.0f && rng_01 < crit_chance);
    const float crit_mult = res.is_crit ? crit_dmg : 1.0f;
    const int32_t dmg = static_cast<int32_t>(std::lround(raw * (1.0f - mitigation) * crit_mult));
    res.final_damage = std::max(1, dmg);
    return res;
}

int32_t CombatCalculator::ComputeFlatMitigatedDamage(float raw_damage,
                                                     const std::string &damage_type,
                                                     const CombatStats &target) {
    if (raw_damage <= 0.0f)
        return 0;
    const bool is_physical = (damage_type != "MAGICAL");
    const float resist = static_cast<float>(
        is_physical ? std::max(0, target.defense) : std::max(0, target.magic_resistance));
    const float mitigation = resist / (resist + 50.0f);
    const int32_t dmg = static_cast<int32_t>(std::lround(raw_damage * (1.0f - mitigation)));
    return std::max(1, dmg);
}

float CombatCalculator::DistSqXz(float x1, float z1, float x2, float z2) {
    const float dx = x2 - x1;
    const float dz = z2 - z1;
    return dx * dx + dz * dz;
}

float CombatCalculator::DistXz(float x1, float z1, float x2, float z2) {
    return std::sqrt(DistSqXz(x1, z1, x2, z2));
}

float CombatCalculator::NormalizeYawDeg(float yaw_deg) {
    if (!std::isfinite(yaw_deg))
        return 0.0f;
    float y = std::fmod(yaw_deg, 360.0f);
    if (y < 0.0f)
        y += 360.0f;
    return y;
}

bool CombatCalculator::InCircleXz(float cx, float cz, float radius, float px, float pz) {
    if (radius < 0.0f)
        return false;
    return DistSqXz(cx, cz, px, pz) <= radius * radius + 1e-4f;
}

bool CombatCalculator::InSectorXz(float ox, float oz, float yaw_deg, float radius, float angle_deg,
                                  float px, float pz) {
    if (radius <= 0.0f || angle_deg <= 0.0f)
        return false;
    const float d2 = DistSqXz(ox, oz, px, pz);
    if (d2 > radius * radius + 1e-4f)
        return false;
    if (angle_deg >= 359.5f || d2 <= kPointBlankMeters * kPointBlankMeters)
        return true;

    const float dist = std::sqrt(d2);
    const float dx = (px - ox) / dist;
    const float dz = (pz - oz) / dist;
    const float rad = NormalizeYawDeg(yaw_deg) * kDegToRad;
    // Unity 左手系：yaw=0 朝向 +Z (0, 1)，yaw=90 朝向 +X (1, 0)
    const float fx = std::sin(rad);
    const float fz = std::cos(rad);
    const float dot = dx * fx + dz * fz;
    const float half_cos = std::cos((angle_deg * 0.5f) * kDegToRad);
    return dot >= half_cos - 1e-4f;
}

void CombatCalculator::ClampTargetPointXz(float ox, float oz, float tx, float tz, float max_range,
                                          float *out_x, float *out_z) {
    if (!std::isfinite(tx) || !std::isfinite(tz)) {
        if (out_x)
            *out_x = ox;
        if (out_z)
            *out_z = oz;
        return;
    }
    const float dx = tx - ox;
    const float dz = tz - oz;
    const float d2 = dx * dx + dz * dz;
    if (max_range > 0.0f && d2 > max_range * max_range) {
        const float d = std::sqrt(d2);
        if (out_x)
            *out_x = ox + dx * (max_range / d);
        if (out_z)
            *out_z = oz + dz * (max_range / d);
        return;
    }
    if (out_x)
        *out_x = tx;
    if (out_z)
        *out_z = tz;
}

bool CombatCalculator::SkillHitsTarget(const SkillTableRow &skill, float ox, float oz,
                                       float yaw_deg, float tx, float tz,
                                       uint64_t target_entity_id, uint64_t cand_id, float cand_x,
                                       float cand_z) {
    const float range = skill.range > 0.0f ? skill.range : 3.5f;
    const float radius = skill.radius > 0.0f ? skill.radius : range;

    if (skill.target_type == "SELF_BUFF") {
        return false;
    }
    if (skill.target_type == "SELF_AOE") {
        return InCircleXz(ox, oz, radius, cand_x, cand_z);
    }
    if (skill.target_type == "SECTOR") {
        const float angle = skill.angle_deg > 0.0f ? skill.angle_deg : 120.0f;
        return InSectorXz(ox, oz, yaw_deg, radius, angle, cand_x, cand_z);
    }
    if (skill.target_type == "SINGLE") {
        if (target_entity_id != 0) {
            if (cand_id != target_entity_id)
                return false;
            return InCircleXz(ox, oz, range + 0.5f, cand_x, cand_z);
        }
        const float angle = skill.angle_deg > 0.0f ? skill.angle_deg : 90.0f;
        return InSectorXz(ox, oz, yaw_deg, range + 0.5f, angle, cand_x, cand_z);
    }
    if (skill.target_type == "LINE") {
        // 穿透箭直线胶囊：沿发射方向固定延伸全射程 range，宽度半径为 hit_r
        float dx = tx - ox;
        float dz = tz - oz;
        float len = std::sqrt(dx * dx + dz * dz);
        if (len <= 1e-4f) {
            const float rad = NormalizeYawDeg(yaw_deg) * kDegToRad;
            dx = std::sin(rad);
            dz = std::cos(rad);
            len = 1.0f;
        }
        const float ux = dx / len;
        const float uz = dz / len;
        const float ex = ox + ux * range;
        const float ez = oz + uz * range;
        const float vx = ex - ox;
        const float vz = ez - oz;
        const float seg_len_sq = vx * vx + vz * vz;
        const float hit_r = skill.radius > 0.0f ? skill.radius : 1.5f;
        if (seg_len_sq <= 1e-6f)
            return InCircleXz(ox, oz, hit_r, cand_x, cand_z);
        float t = ((cand_x - ox) * vx + (cand_z - oz) * vz) / seg_len_sq;
        if (t < 0.0f)
            t = 0.0f;
        else if (t > 1.0f)
            t = 1.0f;
        return InCircleXz(ox + t * vx, oz + t * vz, hit_r, cand_x, cand_z);
    }
    // PROJECTILE：沿发射点 (ox,oz) 到截断落点 (cx,cz) 的飞行线段检测命中（防止弹道穿怪不中）
    // CIRCLE：以受射程约束的落点 (cx,cz) 为圆心结算范围爆炸命中
    float cx = tx;
    float cz = tz;
    ClampTargetPointXz(ox, oz, tx, tz, range, &cx, &cz);
    const float hit_r = skill.radius > 0.0f ? skill.radius : 1.8f;

    if (skill.target_type == "PROJECTILE") {
        // 锁定目标在有效射程内直接保证命中（即使怪物在 200ms 移动帧间略有位移）
        if (target_entity_id != 0 && cand_id == target_entity_id &&
            InCircleXz(ox, oz, range + hit_r, cand_x, cand_z)) {
            return true;
        }
        const float vx = cx - ox;
        const float vz = cz - oz;
        const float seg_len_sq = vx * vx + vz * vz;
        if (seg_len_sq <= 1e-6f) {
            return InCircleXz(cx, cz, hit_r, cand_x, cand_z);
        }
        float t = ((cand_x - ox) * vx + (cand_z - oz) * vz) / seg_len_sq;
        if (t < 0.0f)
            t = 0.0f;
        else if (t > 1.0f)
            t = 1.0f;
        const float proj_x = ox + t * vx;
        const float proj_z = oz + t * vz;
        return InCircleXz(proj_x, proj_z, hit_r, cand_x, cand_z);
    }

    if (target_entity_id != 0 && cand_id == target_entity_id &&
        InCircleXz(ox, oz, range + hit_r, cand_x, cand_z)) {
        return true;
    }
    return InCircleXz(cx, cz, hit_r, cand_x, cand_z);
}

}  // namespace combat
