/**
 * @file MonsterAiFsm.cpp
 * @brief 怪物 AI 状态机核心实现
 */

#include "MonsterAiFsm.h"

#include "BuffRuntime.h"
#include "CombatCalculator.h"
#include "CombatWorld.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace combat {

namespace {

constexpr float kRadToDeg = 180.0f / 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;
constexpr int64_t kBaseAggroThreat = 10;
constexpr float kReturnSpeedMultiplier = 1.4f;
constexpr float kPatrolSpeedMultiplier = 0.45f;
constexpr float kReturnArriveDist = 0.8f;
constexpr float kPatrolNotifyRadius = 65.0f;
constexpr int64_t kPatrolMoveEmitIntervalMs = 600;

CombatStats MonsterStatsOf(const MonsterRuntimeState &m) {
    CombatStats s;
    s.hp = m.hp;
    s.max_hp = m.max_hp;
    s.attack = m.attack;
    s.spell_power = m.spell_power;
    s.defense = m.defense;
    s.magic_resistance = m.magic_resistance;
    s.crit_chance = 0.0f;
    s.crit_damage = 1.0f;
    s.move_speed = m.move_speed;
    s.alive = m.alive;
    return s;
}

bool HasNearbyPlayerForPatrol(const MonsterRuntimeState &m,
                              const std::unordered_map<uint64_t, PlayerCombatView> *players) {
    if (!players || players->empty())
        return true;
    const float r2 = kPatrolNotifyRadius * kPatrolNotifyRadius;
    for (const auto &kv : *players) {
        const auto &p = kv.second;
        if (CombatCalculator::DistSqXz(m.x, m.z, p.x, p.z) <= r2)
            return true;
    }
    return false;
}

void EmitMonsterMoveAoi(MonsterRuntimeState *m, int64_t now_ms, CombatTickOutput *out) {
    if (!m || !out)
        return;
    ++m->state_seq;
    m->last_move_ms = now_ms;
    MonsterAoiEvent aev;
    aev.op = 2;  // MOVE
    aev.snapshot = MonsterAiFsm::BuildSnapshot(*m);
    aev.server_time_ms = now_ms;
    out->monster_aoi.push_back(std::move(aev));
}

void EnterReturnState(MonsterRuntimeState *m, int64_t now_ms, CombatTickOutput *out) {
    m->ai_state = MonsterAiState::Return;
    m->target_player_id = 0;
    m->cast_until_ms = 0;
    m->threat.clear();
    for (const auto &b : m->buffs) {
        if (!out)
            continue;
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
        out->buffs.push_back(std::move(be));
    }
    m->buffs.clear();
}

/** 选出仇恨表中存活且仍在地图上的最高仇恨玩家；顺带清理已离图或已死亡的仇恨条目。 */
PlayerCombatView *SelectTopThreatPlayer(MonsterRuntimeState *m,
                                        std::unordered_map<uint64_t, PlayerCombatView> *players) {
    if (!m || !players)
        return nullptr;
    PlayerCombatView *best = nullptr;
    int64_t best_threat = -1;
    for (auto it = m->threat.begin(); it != m->threat.end();) {
        auto pit = players->find(it->first);
        if (pit == players->end() || !pit->second.stats.alive || pit->second.stats.hp <= 0) {
            it = m->threat.erase(it);
            continue;
        }
        if (it->second > best_threat ||
            (it->second == best_threat && best != nullptr && pit->first < best->player_id)) {
            best_threat = it->second;
            best = &pit->second;
        }
        ++it;
    }
    return best;
}

/** 扫描警戒半径内最近的存活玩家。 */
PlayerCombatView *FindNearestAggroPlayer(const MonsterRuntimeState &m,
                                         std::unordered_map<uint64_t, PlayerCombatView> *players) {
    if (!players || m.aggro_radius <= 0.0f)
        return nullptr;
    const float r2 = m.aggro_radius * m.aggro_radius;
    float best_d2 = std::numeric_limits<float>::max();
    PlayerCombatView *best = nullptr;
    for (auto &kv : *players) {
        auto &p = kv.second;
        if (!p.stats.alive || p.stats.hp <= 0)
            continue;
        const float d2 = CombatCalculator::DistSqXz(m.x, m.z, p.x, p.z);
        if (d2 <= r2 && d2 < best_d2) {
            best_d2 = d2;
            best = &p;
        }
    }
    return best;
}

void ApplyMonsterDamageToPlayer(MonsterRuntimeState *m, PlayerCombatView *target,
                                const SkillTableRow &skill, const MonsterAiTickContext &ctx) {
    if (!m || !target || !ctx.out)
        return;
    const float r01 = ctx.next_rand_01 ? ctx.next_rand_01() : 0.99f;
    DamageCalcResult dmg =
        CombatCalculator::ComputeDamage(MonsterStatsOf(*m), target->stats, skill, r01);
    if (dmg.final_damage <= 0)
        return;

    int32_t hp_loss = dmg.final_damage;
    if (ctx.player_buffs) {
        auto &pbuffs = (*ctx.player_buffs)[target->player_id];
        std::vector<uint32_t> depleted;
        hp_loss =
            BuffRuntime::AbsorbShield(&pbuffs, dmg.final_damage, &dmg.shield_absorbed, &depleted);
        for (uint32_t bid : depleted) {
            CombatBuffEvent be;
            be.target_id = target->player_id;
            be.target_kind = EntityKind::Player;
            be.buff_id = bid;
            be.active = false;
            be.expire_at_ms = ctx.now_ms;
            be.server_time_ms = ctx.now_ms;
            ctx.out->buffs.push_back(std::move(be));
        }
    }

    target->stats.hp = std::max(0, target->stats.hp - hp_loss);
    const bool killed = (target->stats.hp == 0);
    if (killed) {
        target->stats.alive = false;
        m->threat.erase(target->player_id);
        if (ctx.player_buffs) {
            auto it = ctx.player_buffs->find(target->player_id);
            if (it != ctx.player_buffs->end()) {
                for (const auto &b : it->second) {
                    CombatBuffEvent be;
                    be.target_id = target->player_id;
                    be.target_kind = EntityKind::Player;
                    be.buff_id = b.buff_id;
                    be.active = false;
                    be.expire_at_ms = ctx.now_ms;
                    be.server_time_ms = ctx.now_ms;
                    ctx.out->buffs.push_back(std::move(be));
                }
                it->second.clear();
            }
        }
    }

    PlayerHpDelta delta;
    delta.player_id = target->player_id;
    delta.new_hp = target->stats.hp;
    delta.killed = killed;
    delta.combat_ms = ctx.now_ms;
    ctx.out->player_hp_deltas.push_back(delta);

    CombatDamageEvent dev;
    dev.attacker_id = m->monster_id;
    dev.attacker_kind = EntityKind::Monster;
    dev.target_id = target->player_id;
    dev.target_kind = EntityKind::Player;
    dev.skill_id = skill.skill_id;
    dev.damage = hp_loss;
    dev.is_crit = dmg.is_crit;
    dev.shield_absorbed = dmg.shield_absorbed;
    dev.target_hp = target->stats.hp;
    dev.target_max_hp = target->stats.max_hp;
    dev.target_killed = killed;
    dev.server_time_ms = ctx.now_ms;
    ctx.out->damages.push_back(dev);

    if (!killed && skill.buff_id != 0 && ctx.cfg && ctx.player_buffs) {
        if (const BuffTableRow *btpl = ctx.cfg->FindBuff(skill.buff_id)) {
            int64_t exp = 0;
            CombatBuffEvent be;
            be.refreshed = BuffRuntime::ApplyOrRefresh(&(*ctx.player_buffs)[target->player_id], *btpl,
                                        m->monster_id, EntityKind::Monster, ctx.now_ms, &exp);
            be.target_id = target->player_id;
            be.target_kind = EntityKind::Player;
            be.buff_id = btpl->buff_id;
            be.active = true;
            be.expire_at_ms = exp;
            be.server_time_ms = ctx.now_ms;
            ctx.out->buffs.push_back(std::move(be));
        }
    }
}

}  // namespace

MonsterSnapshot MonsterAiFsm::BuildSnapshot(const MonsterRuntimeState &m) {
    MonsterSnapshot s;
    s.monster_id = m.monster_id;
    s.template_id = m.template_id;
    s.name = m.name;
    s.x = m.x;
    s.y = m.y;
    s.z = m.z;
    s.yaw = m.yaw;
    s.vx = m.vx;
    s.vz = m.vz;
    s.hp = m.hp;
    s.max_hp = m.max_hp;
    s.state_seq = m.state_seq;
    s.move_start_ms = m.last_move_ms;
    s.life_state = m.alive ? "ALIVE" : "DEAD";
    return s;
}

float MonsterAiFsm::YawTowardXz(float from_x, float from_z, float to_x, float to_z) {
    const float dx = to_x - from_x;
    const float dz = to_z - from_z;
    if (dx * dx + dz * dz < 1e-6f)
        return 0.0f;
    // Unity 左手系：atan2(dx, dz) 使得 +Z 为 0°，+X 为 90°
    return CombatCalculator::NormalizeYawDeg(std::atan2(dx, dz) * kRadToDeg);
}

bool MonsterAiFsm::MoveTowardWalkable(MonsterRuntimeState *m, float target_x, float target_z,
                                      float speed, float dt_sec,
                                      const MapStaticData *static_data) {
    if (!m || speed <= 0.0f || dt_sec <= 0.0f) {
        if (m) {
            m->vx = 0.0f;
            m->vz = 0.0f;
        }
        return false;
    }

    const float dx = target_x - m->x;
    const float dz = target_z - m->z;
    const float dist = std::sqrt(dx * dx + dz * dz);
    if (dist < 0.05f) {
        m->vx = 0.0f;
        m->vz = 0.0f;
        return false;
    }

    const float step = std::min(dist, speed * dt_sec);
    const float dir_x = dx / dist;
    const float dir_z = dz / dist;
    float nx = m->x + dir_x * step;
    float nz = m->z + dir_z * step;
    m->yaw = YawTowardXz(m->x, m->z, target_x, target_z);

    if (static_data && !static_data->IsWalkable(nx, nz)) {
        // 尝试沿单轴贴墙滑动，避免撞障卡死
        if (static_data->IsWalkable(nx, m->z)) {
            nz = m->z;
        } else if (static_data->IsWalkable(m->x, nz)) {
            nx = m->x;
        } else {
            m->vx = 0.0f;
            m->vz = 0.0f;
            return false;
        }
    }

    const float moved_x = nx - m->x;
    const float moved_z = nz - m->z;
    m->x = nx;
    m->z = nz;
    m->vx = moved_x / dt_sec;
    m->vz = moved_z / dt_sec;
    return (moved_x * moved_x + moved_z * moved_z) > 1e-4f;
}

void MonsterAiFsm::Step(MonsterRuntimeState *m, const MonsterAiTickContext &ctx) {
    if (!m || !m->alive)
        return;

    const float old_x = m->x;
    const float old_z = m->z;
    const bool was_moving = (m->vx * m->vx + m->vz * m->vz) > 0.01f;

    // 1) RETURN 状态：加速直奔出生点，期间免疫新仇恨；到点满血重置回 IDLE_PATROL
    if (m->ai_state == MonsterAiState::Return) {
        const float dist_home = CombatCalculator::DistXz(m->x, m->z, m->spawn_x, m->spawn_z);
        if (dist_home <= kReturnArriveDist) {
            m->x = m->spawn_x;
            m->z = m->spawn_z;
            m->vx = 0.0f;
            m->vz = 0.0f;
            m->hp = m->max_hp;
            m->ai_state = MonsterAiState::IdlePatrol;
            m->next_patrol_ms = ctx.now_ms + 3000;
            EmitMonsterMoveAoi(m, ctx.now_ms, ctx.out);
            return;
        }
        const bool moved = MoveTowardWalkable(m, m->spawn_x, m->spawn_z,
                                              m->move_speed * kReturnSpeedMultiplier, ctx.dt_sec,
                                              ctx.static_data);
        if (!moved) {
            // 若障碍完全挡住回点路线，直接传送回出生点满血重置，避免永久卡死
            m->x = m->spawn_x;
            m->z = m->spawn_z;
            m->vx = 0.0f;
            m->vz = 0.0f;
            m->hp = m->max_hp;
            m->ai_state = MonsterAiState::IdlePatrol;
        }
        EmitMonsterMoveAoi(m, ctx.now_ms, ctx.out);
        return;
    }

    // 2) CAST_TELEGRAPH 读条状态：原地保持朝向等待红圈结算结束
    if (m->ai_state == MonsterAiState::CastTelegraph) {
        m->vx = 0.0f;
        m->vz = 0.0f;
        if (ctx.now_ms >= m->cast_until_ms) {
            m->cast_until_ms = 0;
            m->ai_state = MonsterAiState::Chase;
        }
        if (was_moving)
            EmitMonsterMoveAoi(m, ctx.now_ms, ctx.out);
        return;
    }

    // 3) 若已有仇恨（如被远程技能先手命中），直接切入 CHASE
    PlayerCombatView *target = SelectTopThreatPlayer(m, ctx.players);
    if (!target && m->ai_state == MonsterAiState::IdlePatrol) {
        // 扫描警戒半径内存活玩家
        PlayerCombatView *spotted = FindNearestAggroPlayer(*m, ctx.players);
        if (spotted) {
            m->threat[spotted->player_id] += kBaseAggroThreat;
            target = spotted;
            m->ai_state = MonsterAiState::Chase;
        }
    }

    // 4) 无目标时的待机巡逻逻辑
    if (!target) {
        if (m->ai_state != MonsterAiState::IdlePatrol) {
            // 仇恨目标已死亡或离开地图 → 脱战回出生点满血
            EnterReturnState(m, ctx.now_ms, ctx.out);
            return;
        }

        if (m->patrol_radius > 0.5f) {
            if (!m->has_patrol_target && ctx.now_ms >= m->next_patrol_ms) {
                const float ang = (ctx.next_rand_01 ? ctx.next_rand_01() : 0.25f) * kTwoPi;
                const float r = (0.35f + 0.65f * (ctx.next_rand_01 ? ctx.next_rand_01() : 0.5f)) *
                                m->patrol_radius;
                const float px = m->spawn_x + std::cos(ang) * r;
                const float pz = m->spawn_z + std::sin(ang) * r;
                if (!ctx.static_data || ctx.static_data->IsWalkable(px, pz)) {
                    m->patrol_x = px;
                    m->patrol_z = pz;
                    m->has_patrol_target = true;
                } else {
                    m->next_patrol_ms = ctx.now_ms + 2000;
                }
            }

            if (m->has_patrol_target) {
                const float d = CombatCalculator::DistXz(m->x, m->z, m->patrol_x, m->patrol_z);
                if (d <= 0.35f) {
                    m->has_patrol_target = false;
                    m->vx = 0.0f;
                    m->vz = 0.0f;
                    m->next_patrol_ms = ctx.now_ms + 3500;
                    if (was_moving && HasNearbyPlayerForPatrol(*m, ctx.players))
                        EmitMonsterMoveAoi(m, ctx.now_ms, ctx.out);
                } else {
                    const float eff_speed = m->move_speed * kPatrolSpeedMultiplier *
                                            BuffRuntime::MoveSpeedMultiplier(m->buffs);
                    const bool moved = MoveTowardWalkable(m, m->patrol_x, m->patrol_z, eff_speed,
                                                          ctx.dt_sec, ctx.static_data);
                    if (!moved) {
                        m->has_patrol_target = false;
                        m->next_patrol_ms = ctx.now_ms + 2500;
                    }
                    const bool due =
                        !was_moving || !moved ||
                        (ctx.now_ms - m->last_move_ms) >= kPatrolMoveEmitIntervalMs;
                    if ((moved || was_moving) && due &&
                        HasNearbyPlayerForPatrol(*m, ctx.players))
                        EmitMonsterMoveAoi(m, ctx.now_ms, ctx.out);
                }
            }
        }
        return;
    }

    // 5) 战斗态（CHASE / ATTACK）：首先检查是否超出脱战半径 leash_radius
    m->ai_state = MonsterAiState::Chase;
    m->target_player_id = target->player_id;
    m->has_patrol_target = false;

    const float dist_from_spawn = CombatCalculator::DistXz(m->x, m->z, m->spawn_x, m->spawn_z);
    if (m->leash_radius > 0.0f && dist_from_spawn > m->leash_radius) {
        EnterReturnState(m, ctx.now_ms, ctx.out);
        return;
    }

    const float dist_to_target = CombatCalculator::DistXz(m->x, m->z, target->x, target->z);
    m->yaw = YawTowardXz(m->x, m->z, target->x, target->z);

    // 6) 优先检查 Boss/特殊预警技能（如 2001 FlameShock）
    if (m->special_skill_id != 0 && ctx.now_ms >= m->special_cd_until_ms && ctx.cfg) {
        if (const SkillTableRow *sp = ctx.cfg->FindSkill(m->special_skill_id)) {
            const float sp_range = sp->range > 0.0f ? sp->range : m->attack_range;
            if (dist_to_target <= sp_range) {
                m->vx = 0.0f;
                m->vz = 0.0f;
                const int32_t sp_cd =
                    m->special_cooldown_ms > 0 ? m->special_cooldown_ms : sp->cooldown_ms;
                m->special_cd_until_ms = ctx.now_ms + std::max(1000, sp_cd);

                if (sp->telegraph_ms > 0 && ctx.pending_telegraphs && ctx.out) {
                    const uint64_t tgid = ctx.alloc_telegraph_id ? ctx.alloc_telegraph_id() : 1;
                    const int64_t trigger_at = ctx.now_ms + sp->telegraph_ms;
                    const float radius = sp->radius > 0.0f ? sp->radius : 4.5f;

                    PendingTelegraph tg;
                    tg.telegraph_id = tgid;
                    tg.caster_id = m->monster_id;
                    tg.skill_id = sp->skill_id;
                    tg.center_x = target->x;
                    tg.center_z = target->z;
                    tg.radius = radius;
                    tg.trigger_at_ms = trigger_at;
                    ctx.pending_telegraphs->push_back(tg);

                    CombatTelegraphEvent tev;
                    tev.telegraph_id = tgid;
                    tev.caster_id = m->monster_id;
                    tev.skill_id = sp->skill_id;
                    tev.center_x = target->x;
                    tev.center_z = target->z;
                    tev.radius = radius;
                    tev.trigger_at_ms = trigger_at;
                    tev.server_time_ms = ctx.now_ms;
                    ctx.out->telegraphs.push_back(tev);

                    m->ai_state = MonsterAiState::CastTelegraph;
                    m->cast_until_ms = trigger_at;
                    if (was_moving)
                        EmitMonsterMoveAoi(m, ctx.now_ms, ctx.out);
                    return;
                }
            }
        }
    }

    // 7) 若在攻击射程内 → 停止移动并尝试普攻
    if (dist_to_target <= m->attack_range) {
        m->vx = 0.0f;
        m->vz = 0.0f;
        m->ai_state = MonsterAiState::Attack;
        if (was_moving)
            EmitMonsterMoveAoi(m, ctx.now_ms, ctx.out);

        if (ctx.now_ms >= m->attack_cd_until_ms) {
            m->attack_cd_until_ms = ctx.now_ms + std::max(400, m->attack_cooldown_ms);

            SkillTableRow fallback;
            const SkillTableRow *basic =
                (ctx.cfg && m->basic_skill_id != 0) ? ctx.cfg->FindSkill(m->basic_skill_id) : nullptr;
            if (!basic) {
                fallback.skill_id = m->basic_skill_id != 0 ? m->basic_skill_id : 2101;
                fallback.name = "MonsterAttack";
                fallback.damage_type = (m->spell_power > m->attack) ? "MAGICAL" : "PHYSICAL";
                fallback.target_type = "SINGLE";
                fallback.base_damage = 4;
                fallback.power_scale = 1.0f;
                basic = &fallback;
            }

            if (ctx.out) {
                CombatSkillCastEvent cev;
                cev.caster_id = m->monster_id;
                cev.caster_kind = EntityKind::Monster;
                cev.skill_id = basic->skill_id;
                cev.target_entity_id = target->player_id;
                cev.origin_x = m->x;
                cev.origin_z = m->z;
                cev.target_x = target->x;
                cev.target_z = target->z;
                cev.yaw = m->yaw;
                cev.server_time_ms = ctx.now_ms;
                ctx.out->casts.push_back(cev);
            }

            ApplyMonsterDamageToPlayer(m, target, *basic, ctx);
        }
        return;
    }

    // 8) 在射程外 → 沿防穿墙路径追击目标
    const float eff_speed = m->move_speed * BuffRuntime::MoveSpeedMultiplier(m->buffs);
    MoveTowardWalkable(m, target->x, target->z, eff_speed, ctx.dt_sec, ctx.static_data);
    const float moved_d2 = CombatCalculator::DistSqXz(old_x, old_z, m->x, m->z);
    if (moved_d2 >= 0.02f || (was_moving && moved_d2 < 1e-4f))
        EmitMonsterMoveAoi(m, ctx.now_ms, ctx.out);
}

}  // namespace combat
