/**
 * @file CombatWorld.cpp
 * @brief 权威战斗世界核心实现（刷怪、技能结算、Buff DOT、死亡掉落与重生）
 */

#include "CombatWorld.h"

#include "BuffRuntime.h"
#include "CombatCalculator.h"
#include "Logging.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace combat {

namespace {

constexpr float kTwoPi = 6.28318530717958647692f;
constexpr int64_t kCorpsePersistMs = 2000;

}  // namespace

CombatWorld &CombatWorld::Instance() {
    static CombatWorld inst;
    return inst;
}

CombatWorld::CombatWorld() : rng_(std::random_device{}()) {}

void CombatWorld::ResetForTest() {
    std::lock_guard<std::mutex> lk(mu_);
    maps_.clear();
    next_monster_id_ = kMonsterEntityIdBase + 1;
    next_kill_seq_ = 1;
}

void CombatWorld::SetDeterministicSeedForTest(uint64_t seed) {
    std::lock_guard<std::mutex> lk(mu_);
    rng_.seed(seed);
}

float CombatWorld::NextRand01Locked() {
    std::uniform_real_distribution<float> dist(0.0f, 1.0f);
    return dist(rng_);
}

uint32_t CombatWorld::NextRandRangeLocked(uint32_t min_v, uint32_t max_v) {
    if (max_v <= min_v)
        return min_v;
    std::uniform_int_distribution<uint32_t> dist(min_v, max_v);
    return dist(rng_);
}

MonsterSnapshot CombatWorld::ToSnapshot(const MonsterRuntimeState &m) {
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

CombatStats CombatWorld::MonsterCombatStats(const MonsterRuntimeState &m) {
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

size_t CombatWorld::EnsureMapSpawned(uint64_t map_instance_id, uint64_t map_template_id,
                                     const std::shared_ptr<const MapStaticData> &static_data,
                                     const std::shared_ptr<const ConfigTableSnapshot> &cfg) {
    if (map_instance_id == 0 || map_template_id == 0 || !cfg)
        return 0;
    std::lock_guard<std::mutex> lk(mu_);
    auto &ms = maps_[map_instance_id];
    ms.map_instance_id = map_instance_id;
    ms.map_template_id = map_template_id;
    if (static_data)
        ms.static_data = static_data;
    if (ms.spawned)
        return ms.monsters.size();

    ms.spawned = true;
    const auto spawns = cfg->SpawnsForMap(map_template_id);
    size_t created = 0;
    for (const SpawnPointRow *sp : spawns) {
        const MonsterTableRow *tpl = cfg->FindMonster(sp->monster_template_id);
        if (!tpl)
            continue;
        for (uint32_t i = 0; i < sp->count; ++i) {
            float sx = sp->x;
            float sy = sp->y;
            float sz = sp->z;
            if (sp->count > 1 && sp->scatter_radius > 0.0f) {
                const float angle = kTwoPi * (static_cast<float>(i) / static_cast<float>(sp->count));
                sx += std::cos(angle) * sp->scatter_radius;
                sz += std::sin(angle) * sp->scatter_radius;
            }
            if (ms.static_data && !ms.static_data->IsWalkable(sx, sz)) {
                float nx = sx, ny = sy, nz = sz;
                if (ms.static_data->FindNearbySpawn(sp->spawn_id + i, sp->x, sp->y, sp->z, 16, &nx,
                                                    &ny, &nz)) {
                    sx = nx;
                    sy = ny;
                    sz = nz;
                } else if (ms.static_data->IsWalkable(sp->x, sp->z)) {
                    sx = sp->x;
                    sz = sp->z;
                }
            }

            MonsterRuntimeState m;
            m.monster_id = next_monster_id_++;
            m.template_id = tpl->template_id;
            m.spawn_id = sp->spawn_id;
            m.map_instance_id = map_instance_id;
            m.name = tpl->name;
            m.is_boss = tpl->is_boss;
            m.spawn_x = sx;
            m.spawn_y = sy;
            m.spawn_z = sz;
            m.x = sx;
            m.y = sy;
            m.z = sz;
            m.yaw = 0.0f;
            m.patrol_radius = sp->patrol_radius;
            m.hp = tpl->max_hp;
            m.max_hp = tpl->max_hp;
            m.attack = tpl->attack;
            m.spell_power = tpl->spell_power;
            m.defense = tpl->defense;
            m.magic_resistance = tpl->magic_resistance;
            m.move_speed = tpl->move_speed;
            m.aggro_radius = tpl->aggro_radius;
            m.leash_radius = tpl->leash_radius;
            m.attack_range = tpl->attack_range;
            m.attack_cooldown_ms = tpl->attack_cooldown_ms;
            m.basic_skill_id = tpl->basic_skill_id;
            m.special_skill_id = tpl->special_skill_id;
            m.special_cooldown_ms = tpl->special_cooldown_ms;
            m.respawn_sec = tpl->respawn_sec;
            m.loot_top_n = tpl->loot_top_n;
            m.alive = true;
            m.state_seq = 1;
            ms.monsters[m.monster_id] = std::move(m);
            ++created;
        }
    }
    if (created > 0) {
        LOG_INFO << "CombatWorld spawned monsters=" << created << " map_instance=" << map_instance_id
                 << " map_template=" << map_template_id;
    }
    return created;
}

uint64_t CombatWorld::SpawnMonsterForTest(uint64_t map_instance_id, const MonsterTableRow &tpl,
                                          float x, float y, float z, float yaw) {
    std::lock_guard<std::mutex> lk(mu_);
    auto &ms = maps_[map_instance_id];
    ms.map_instance_id = map_instance_id;
    ms.spawned = true;
    MonsterRuntimeState m;
    m.monster_id = next_monster_id_++;
    m.template_id = tpl.template_id;
    m.map_instance_id = map_instance_id;
    m.name = tpl.name;
    m.is_boss = tpl.is_boss;
    m.spawn_x = x;
    m.spawn_y = y;
    m.spawn_z = z;
    m.x = x;
    m.y = y;
    m.z = z;
    m.yaw = yaw;
    m.hp = tpl.max_hp;
    m.max_hp = tpl.max_hp;
    m.attack = tpl.attack;
    m.spell_power = tpl.spell_power;
    m.defense = tpl.defense;
    m.magic_resistance = tpl.magic_resistance;
    m.move_speed = tpl.move_speed;
    m.aggro_radius = tpl.aggro_radius;
    m.leash_radius = tpl.leash_radius;
    m.attack_range = tpl.attack_range;
    m.attack_cooldown_ms = tpl.attack_cooldown_ms;
    m.basic_skill_id = tpl.basic_skill_id;
    m.special_skill_id = tpl.special_skill_id;
    m.special_cooldown_ms = tpl.special_cooldown_ms;
    m.respawn_sec = tpl.respawn_sec;
    m.loot_top_n = tpl.loot_top_n;
    m.alive = true;
    m.state_seq = 1;
    const uint64_t id = m.monster_id;
    ms.monsters[id] = std::move(m);
    return id;
}

void CombatWorld::UnloadMap(uint64_t map_instance_id) {
    if (map_instance_id == 0)
        return;
    std::lock_guard<std::mutex> lk(mu_);
    maps_.erase(map_instance_id);
}

void CombatWorld::ListLiveMonsters(uint64_t map_instance_id,
                                   std::vector<MonsterSnapshot> *out) const {
    if (!out || map_instance_id == 0)
        return;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = maps_.find(map_instance_id);
    if (it == maps_.end())
        return;
    for (const auto &kv : it->second.monsters) {
        if (!kv.second.alive)
            continue;
        out->push_back(ToSnapshot(kv.second));
    }
}

void CombatWorld::HandleMonsterKilledLocked(MonsterRuntimeState *m, uint64_t killer_player_id,
                                            int64_t now_ms,
                                            const std::shared_ptr<const ConfigTableSnapshot> &cfg,
                                            CombatTickOutput *out) {
    if (!m)
        return;
    m->alive = false;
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

    caster_stats->mp -= skill->mp_cost;
    if (out_cd_ms)
        *out_cd_ms = skill->cooldown_ms;
    out->map_instance_id = in.map_instance_id;

    std::lock_guard<std::mutex> lk(mu_);
    auto mit = maps_.find(in.map_instance_id);

    // 解析目标坐标：若指定了存活目标实体且未显式传入落点，则以目标当前位置作为落点
    float tx = in.target_x;
    float tz = in.target_z;
    if (in.target_entity_id != 0 && mit != maps_.end()) {
        auto tit = mit->second.monsters.find(in.target_entity_id);
        if (tit != mit->second.monsters.end() && tit->second.alive && !in.has_explicit_target_pos) {
            tx = tit->second.x;
            tz = tit->second.z;
        }
    } else if (!in.has_explicit_target_pos) {
        // 未指定落点与目标时，按施法朝向前方投射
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

    if (mit == maps_.end() || (skill->base_damage <= 0 && skill->power_scale <= 0.0f))
        return true;

    for (auto &kv : mit->second.monsters) {
        MonsterRuntimeState &m = kv.second;
        if (!m.alive)
            continue;
        if (!CombatCalculator::SkillHitsTarget(*skill, in.origin_x, in.origin_z, in.yaw_deg, tx, tz,
                                               in.target_entity_id, m.monster_id, m.x, m.z)) {
            continue;
        }

        const CombatStats target_stats = MonsterCombatStats(m);
        DamageCalcResult dmg =
            CombatCalculator::ComputeDamage(*caster_stats, target_stats, *skill, NextRand01Locked());
        if (dmg.final_damage <= 0)
            continue;

        std::vector<uint32_t> depleted_shields;
        const int32_t hp_loss =
            BuffRuntime::AbsorbShield(&m.buffs, dmg.final_damage, &dmg.shield_absorbed,
                                      &depleted_shields);
        for (uint32_t bid : depleted_shields) {
            CombatBuffEvent be;
            be.target_id = m.monster_id;
            be.target_kind = EntityKind::Monster;
            be.buff_id = bid;
            be.active = false;
            be.expire_at_ms = in.now_ms;
            be.server_time_ms = in.now_ms;
            out->buffs.push_back(std::move(be));
        }

        m.hp = std::max(0, m.hp - hp_loss);
        m.threat[in.player_id] += std::max(1, hp_loss + dmg.shield_absorbed);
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

        if (!killed && skill->buff_id != 0 && cfg) {
            if (const BuffTableRow *btpl = cfg->FindBuff(skill->buff_id)) {
                int64_t expire_at = 0;
                BuffRuntime::ApplyOrRefresh(&m.buffs, *btpl, in.player_id, EntityKind::Player,
                                            in.now_ms, &expire_at);
                CombatBuffEvent be;
                be.target_id = m.monster_id;
                be.target_kind = EntityKind::Monster;
                be.buff_id = btpl->buff_id;
                be.active = true;
                be.expire_at_ms = expire_at;
                be.server_time_ms = in.now_ms;
                out->buffs.push_back(std::move(be));
            }
        }

        if (killed) {
            HandleMonsterKilledLocked(&m, in.player_id, in.now_ms, cfg, out);
        }
    }
    return true;
}

void CombatWorld::Tick(int64_t now_ms, const std::shared_ptr<const ConfigTableSnapshot> &cfg,
                       std::vector<CombatTickOutput> *out_per_map) {
    if (!out_per_map)
        return;
    std::lock_guard<std::mutex> lk(mu_);
    for (auto &mkv : maps_) {
        CombatTickOutput out;
        out.map_instance_id = mkv.first;

        for (auto &kv : mkv.second.monsters) {
            MonsterRuntimeState &m = kv.second;
            if (m.alive) {
                if (m.buffs.empty())
                    continue;
                std::vector<BuffDotTick> dots;
                std::vector<uint32_t> expired;
                BuffRuntime::Tick(&m.buffs, now_ms, &dots, &expired);

                for (const auto &dt : dots) {
                    if (!m.alive)
                        break;
                    const int32_t raw_mit = CombatCalculator::ComputeFlatMitigatedDamage(
                        dt.raw_damage, dt.damage_type, MonsterCombatStats(m));
                    int32_t absorbed = 0;
                    std::vector<uint32_t> depleted;
                    const int32_t hp_loss =
                        BuffRuntime::AbsorbShield(&m.buffs, raw_mit, &absorbed, &depleted);
                    for (uint32_t bid : depleted) {
                        CombatBuffEvent be;
                        be.target_id = m.monster_id;
                        be.target_kind = EntityKind::Monster;
                        be.buff_id = bid;
                        be.active = false;
                        be.expire_at_ms = now_ms;
                        be.server_time_ms = now_ms;
                        out.buffs.push_back(std::move(be));
                    }
                    m.hp = std::max(0, m.hp - hp_loss);
                    if (dt.caster_kind == EntityKind::Player && dt.caster_id != 0)
                        m.threat[dt.caster_id] += std::max(1, hp_loss + absorbed);
                    const bool killed = (m.hp == 0);

                    CombatDamageEvent dev;
                    dev.attacker_id = dt.caster_id;
                    dev.attacker_kind = dt.caster_kind;
                    dev.target_id = m.monster_id;
                    dev.target_kind = EntityKind::Monster;
                    dev.skill_id = dt.buff_id;
                    dev.damage = hp_loss;
                    dev.is_crit = false;
                    dev.shield_absorbed = absorbed;
                    dev.target_hp = m.hp;
                    dev.target_max_hp = m.max_hp;
                    dev.target_killed = killed;
                    dev.server_time_ms = now_ms;
                    out.damages.push_back(std::move(dev));

                    if (killed) {
                        HandleMonsterKilledLocked(
                            &m, dt.caster_kind == EntityKind::Player ? dt.caster_id : 0, now_ms,
                            cfg, &out);
                    }
                }
                for (uint32_t bid : expired) {
                    CombatBuffEvent be;
                    be.target_id = m.monster_id;
                    be.target_kind = EntityKind::Monster;
                    be.buff_id = bid;
                    be.active = false;
                    be.expire_at_ms = now_ms;
                    be.server_time_ms = now_ms;
                    out.buffs.push_back(std::move(be));
                }
            } else {
                // 1) 死亡 2 秒后发 AOI LEAVE 清理尸体
                if (m.corpse_leave_at_ms > 0 && now_ms >= m.corpse_leave_at_ms) {
                    m.corpse_leave_at_ms = 0;
                    MonsterAoiEvent aev;
                    aev.op = 3;  // LEAVE
                    aev.snapshot = ToSnapshot(m);
                    aev.server_time_ms = now_ms;
                    out.monster_aoi.push_back(std::move(aev));
                }
                // 2) 野外怪物定时满血重生并发 AOI ENTER
                if (m.respawn_at_ms > 0 && now_ms >= m.respawn_at_ms) {
                    m.respawn_at_ms = 0;
                    m.corpse_leave_at_ms = 0;
                    m.alive = true;
                    m.hp = m.max_hp;
                    m.x = m.spawn_x;
                    m.y = m.spawn_y;
                    m.z = m.spawn_z;
                    m.vx = 0.0f;
                    m.vz = 0.0f;
                    m.threat.clear();
                    m.buffs.clear();
                    ++m.state_seq;
                    m.last_move_ms = now_ms;

                    MonsterAoiEvent aev;
                    aev.op = 1;  // ENTER
                    aev.snapshot = ToSnapshot(m);
                    aev.server_time_ms = now_ms;
                    out.monster_aoi.push_back(std::move(aev));
                }
            }
        }

        if (!out.Empty())
            out_per_map->push_back(std::move(out));
    }
}

}  // namespace combat
