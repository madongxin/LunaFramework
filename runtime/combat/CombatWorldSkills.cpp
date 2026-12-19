/**
 * @file CombatWorldSkills.cpp
 * @brief 技能命中与怪物死亡结算。掉落与周期伤害仍共用战斗世界的随机数序列。
 */

#include "CombatWorld.h"

#include "BuffRuntime.h"
#include "CombatCalculator.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace combat {


namespace {

constexpr int64_t kCorpsePersistMs = 2000;

}  // namespace

void CombatWorld::HandleMonsterKilledLocked(MonsterRuntimeState *m, uint64_t killer_player_id,
                                            int64_t now_ms,
                                            const std::shared_ptr<const ConfigTableSnapshot> &cfg,
                                            CombatTickOutput *out) {
    if (!m)
        return;
    m->alive = false;
    m->ai_state = MonsterAiState::Dead;
    m->target_player_id = 0;
    m->cast_until_ms = 0;
    m->hp = 0;
    m->vx = 0.0f;
    m->vz = 0.0f;
    ++m->state_seq;
    m->corpse_leave_at_ms = now_ms + kCorpsePersistMs;
    m->respawn_at_ms =
        (m->respawn_sec > 0) ? (now_ms + static_cast<int64_t>(m->respawn_sec) * 1000) : 0;

    for (const auto &b : m->buffs) {
        CombatBuffEvent be;
        be.target_id = m->monster_id;
        be.monster_x = m->x;
        be.monster_z = m->z;
        be.caster_player = b.caster_kind == EntityKind::Player ? b.caster_id : 0;
        be.target_kind = EntityKind::Monster;
        be.buff_id = b.buff_id;
        be.active = false;
        be.expire_at_ms = now_ms;
        be.server_time_ms = now_ms;
        if (out)
            out->buffs.push_back(std::move(be));
    }
    m->buffs.clear();

    // 按仇恨排名选取前 loot_top_n 名玩家发奖（无仇恨记录时回退击杀者）
    std::vector<std::pair<uint64_t, int64_t>> ranked(m->threat.begin(), m->threat.end());
    std::sort(ranked.begin(), ranked.end(),
              [](const auto &a, const auto &b) { return a.second > b.second; });
    std::vector<uint64_t> winners;
    const int32_t top_n = std::max(1, m->loot_top_n);
    for (const auto &kv : ranked) {
        if (static_cast<int32_t>(winners.size()) >= top_n)
            break;
        if (kv.first != 0)
            winners.push_back(kv.first);
    }
    if (winners.empty() && killer_player_id != 0)
        winners.push_back(killer_player_id);
    m->threat.clear();

    const MonsterTableRow *tpl = cfg ? cfg->FindMonster(m->template_id) : nullptr;
    if (!tpl || tpl->loot.empty() || !out)
        return;

    const uint64_t kill_seq = next_kill_seq_++;
    for (uint64_t pid : winners) {
        CombatLootEvent le;
        le.monster_id = m->monster_id;
        le.template_id = m->template_id;
        le.kill_seq = kill_seq;
        le.player_id = pid;
        for (const auto &row : tpl->loot) {
            if (row.drop_chance < 1.0f && NextRand01Locked() > row.drop_chance)
                continue;
            const uint32_t cnt = NextRandRangeLocked(row.min_count, row.max_count);
            if (cnt > 0)
                le.items.emplace_back(row.item_id, cnt);
        }
        if (!le.items.empty())
            out->loots.push_back(std::move(le));
    }
}

bool CombatWorld::CastPlayerSkill(const SkillCastInput &in, CombatStats *caster_stats,
                                  const std::shared_ptr<const ConfigTableSnapshot> &cfg,
                                  CombatTickOutput *out, std::string *err_code,
                                  int32_t *out_cd_ms) {
    if (!caster_stats || !out) {
        if (err_code)
            *err_code = "ERR_INVALID_ARG";
        return false;
    }
    if (!caster_stats->alive || caster_stats->hp <= 0) {
        if (err_code)
            *err_code = "ERR_PLAYER_DEAD";
        return false;
    }

    SkillTableRow fallback;
    const SkillTableRow *skill = cfg ? cfg->FindSkill(in.skill_id) : nullptr;
    if (!skill) {
        fallback.skill_id = in.skill_id;
        fallback.name = "Skill";
        fallback.cooldown_ms = (in.skill_id == 2001) ? 3000 : 1500;
        fallback.range = 3.5f;
        fallback.radius = 3.5f;
        fallback.angle_deg = 120.0f;
        fallback.mp_cost = 0;
        fallback.base_damage = 0;
        fallback.power_scale = 0.0f;
        skill = &fallback;
    }

    if (caster_stats->mp < skill->mp_cost) {
        if (err_code)
            *err_code = "ERR_NOT_ENOUGH_MP";
        return false;
    }

    std::lock_guard<std::mutex> lk(mu_);
    auto pbit = player_buffs_.find(in.player_id);
    if (pbit != player_buffs_.end() && BuffRuntime::HasStun(pbit->second)) {
        if (err_code)
            *err_code = "ERR_PLAYER_CONTROLLED";
        return false;
    }

    caster_stats->mp -= skill->mp_cost;
    if (out_cd_ms)
        *out_cd_ms = skill->cooldown_ms;
    out->map_instance_id = in.map_instance_id;

    auto mit = maps_.find(in.map_instance_id);

    float tx = in.target_x;
    float tz = in.target_z;
    if (in.target_entity_id != 0 && mit != maps_.end()) {
        auto tit = mit->second.monsters.find(in.target_entity_id);
        if (tit != mit->second.monsters.end() && tit->second.alive) {
            // 锁定存活目标时始终以服务端权威坐标为准，避免客户端插值延迟导致远程技能空放
            tx = tit->second.x;
            tz = tit->second.z;
        }
    } else if (!in.has_explicit_target_pos) {
        constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
        const float rad = CombatCalculator::NormalizeYawDeg(in.yaw_deg) * kDegToRad;
        const float proj_dist =
            (skill->target_type == "PROJECTILE" || skill->target_type == "CIRCLE")
                ? std::min(skill->range, 10.0f)
                : skill->range;
        tx = in.origin_x + std::sin(rad) * proj_dist;
        tz = in.origin_z + std::cos(rad) * proj_dist;
    }

    if (skill->target_type == "PROJECTILE" || skill->target_type == "CIRCLE") {
        CombatCalculator::ClampTargetPointXz(in.origin_x, in.origin_z, tx, tz, skill->range, &tx,
                                             &tz);
    }

    CombatSkillCastEvent cast_ev;
    cast_ev.caster_id = in.player_id;
    cast_ev.caster_kind = EntityKind::Player;
    cast_ev.skill_id = skill->skill_id;
    cast_ev.target_entity_id = in.target_entity_id;
    cast_ev.origin_x = in.origin_x;
    cast_ev.origin_z = in.origin_z;
    cast_ev.target_x = tx;
    cast_ev.target_z = tz;
    cast_ev.yaw = CombatCalculator::NormalizeYawDeg(in.yaw_deg);
    cast_ev.server_time_ms = in.now_ms;
    out->casts.push_back(cast_ev);

    // 自增益 Buff（1003 护盾、1004 鹰眼 STAT_BUFF 及 SELF_BUFF 技能）施加于施法者自身
    const BuffTableRow *skill_buff =
        (skill->buff_id != 0 && cfg) ? cfg->FindBuff(skill->buff_id) : nullptr;
    const bool is_self_buff =
        (skill_buff != nullptr &&
         (skill->target_type == "SELF_BUFF" || skill_buff->kind == "SHIELD" ||
          skill_buff->kind == "STAT_BUFF"));
    if (is_self_buff) {
        int64_t expire_at = 0;
        CombatBuffEvent be;
        be.refreshed = BuffRuntime::ApplyOrRefresh(&player_buffs_[in.player_id], *skill_buff, in.player_id,
                                    EntityKind::Player, in.now_ms, &expire_at);
        be.target_id = in.player_id;
        be.target_kind = EntityKind::Player;
        be.buff_id = skill_buff->buff_id;
        be.active = true;
        be.expire_at_ms = expire_at;
        be.server_time_ms = in.now_ms;
        out->buffs.push_back(std::move(be));
    }

    if (mit == maps_.end() || skill->target_type == "SELF_BUFF" ||
        (skill->base_damage <= 0 && skill->power_scale <= 0.0f))
        return true;

    // 施法者生效中的 STAT_BUFF（如鹰眼）叠加到本次伤害计算属性副本
    CombatStats effective_caster = *caster_stats;
    auto pb_now = player_buffs_.find(in.player_id);
    if (pb_now != player_buffs_.end()) {
        BuffRuntime::ApplyCombatStatBuffs(pb_now->second, &effective_caster);
    }

    // 收集命中候选怪物，按锁定目标优先 + 距施法者距离升序排序，并遵循 target_limit
    struct HitCand {
        MonsterRuntimeState *m = nullptr;
        bool is_locked = false;
        float dist_sq = 0.0f;
    };
    std::vector<HitCand> hits;
    for (auto &kv : mit->second.monsters) {
        MonsterRuntimeState &m = kv.second;
        if (!m.alive || m.ai_state == MonsterAiState::Return)
            continue;
        if (!CombatCalculator::SkillHitsTarget(*skill, in.origin_x, in.origin_z, in.yaw_deg, tx, tz,
                                               in.target_entity_id, m.monster_id, m.x, m.z)) {
            continue;
        }
        HitCand hc;
        hc.m = &m;
        hc.is_locked = (in.target_entity_id != 0 && m.monster_id == in.target_entity_id);
        hc.dist_sq = CombatCalculator::DistSqXz(in.origin_x, in.origin_z, m.x, m.z);
        hits.push_back(hc);
    }
    if (hits.size() > 1) {
        std::sort(hits.begin(), hits.end(), [](const HitCand &a, const HitCand &b) {
            if (a.is_locked != b.is_locked)
                return a.is_locked > b.is_locked;
            if (a.dist_sq != b.dist_sq)
                return a.dist_sq < b.dist_sq;
            return a.m->monster_id < b.m->monster_id;
        });
    }
    if (skill->target_limit > 0 &&
        hits.size() > static_cast<size_t>(skill->target_limit)) {
        hits.resize(static_cast<size_t>(skill->target_limit));
    }

    for (const auto &hc : hits) {
        MonsterRuntimeState &m = *hc.m;
        const CombatStats target_stats = MonsterCombatStats(m);
        DamageCalcResult dmg =
            CombatCalculator::ComputeDamage(effective_caster, target_stats, *skill, NextRand01Locked());
        if (dmg.final_damage <= 0)
            continue;

        std::vector<RemovedBuff> depleted_shields;
        const int32_t hp_loss =
            BuffRuntime::AbsorbShield(&m.buffs, dmg.final_damage, &dmg.shield_absorbed,
                                      nullptr, &depleted_shields);
        for (const auto &removed : depleted_shields) {
            CombatBuffEvent be;
            be.target_id = m.monster_id;
            be.monster_x = m.x;
            be.monster_z = m.z;
            be.target_kind = EntityKind::Monster;
            be.caster_player = removed.caster_player;
            be.buff_id = removed.id;
            be.active = false;
            be.expire_at_ms = in.now_ms;
            be.server_time_ms = in.now_ms;
            out->buffs.push_back(std::move(be));
        }

        m.hp = std::max(0, m.hp - hp_loss);
        m.threat[in.player_id] += std::max(1, hp_loss + dmg.shield_absorbed);
        if (m.ai_state == MonsterAiState::IdlePatrol && m.hp > 0)
            m.ai_state = MonsterAiState::Chase;
        const bool killed = (m.hp == 0);

        CombatDamageEvent dev;
        dev.attacker_id = in.player_id;
        dev.attacker_kind = EntityKind::Player;
        dev.target_id = m.monster_id;
        dev.target_kind = EntityKind::Monster;
        dev.skill_id = skill->skill_id;
        dev.damage = hp_loss;
        dev.is_crit = dmg.is_crit;
        dev.shield_absorbed = dmg.shield_absorbed;
        dev.target_hp = m.hp;
        dev.target_max_hp = m.max_hp;
        dev.target_killed = killed;
        dev.server_time_ms = in.now_ms;
        out->damages.push_back(dev);

        if (!killed && skill_buff != nullptr && !is_self_buff) {
            int64_t expire_at = 0;
            CombatBuffEvent be;
            be.refreshed = BuffRuntime::ApplyOrRefresh(&m.buffs, *skill_buff, in.player_id, EntityKind::Player,
                                        in.now_ms, &expire_at);
            be.target_id = m.monster_id;
            be.monster_x = m.x;
            be.monster_z = m.z;
            be.target_kind = EntityKind::Monster;
            be.caster_player = in.player_id;
            be.buff_id = skill_buff->buff_id;
            be.active = true;
            be.expire_at_ms = expire_at;
            be.server_time_ms = in.now_ms;
            out->buffs.push_back(std::move(be));
        }

        if (killed) {
            HandleMonsterKilledLocked(&m, in.player_id, in.now_ms, cfg, out);
        }
    }
    return true;
}

}  // namespace combat
