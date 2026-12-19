/**
 * @file CombatWorld.cpp
 * @brief 战斗世界与随机数状态、怪物生成、玩家离开和重生。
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

}  // namespace

CombatWorld &CombatWorld::Instance() {
    static CombatWorld inst;
    return inst;
}

CombatWorld::CombatWorld() : rng_(std::random_device{}()) {}

void CombatWorld::ResetForTest() {
    std::lock_guard<std::mutex> lk(mu_);
    maps_.clear();
    player_buffs_.clear();
    next_monster_id_ = kMonsterEntityIdBase + 1;
    next_kill_seq_ = 1;
    next_telegraph_id_ = 1;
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
    return MonsterAiFsm::BuildSnapshot(m);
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
            m.ai_state = MonsterAiState::IdlePatrol;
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

uint64_t CombatWorld::SpawnMonsterForTest(
    uint64_t map_instance_id, const MonsterTableRow &tpl, float x, float y, float z, float yaw,
    const std::shared_ptr<const MapStaticData> &static_data) {
    std::lock_guard<std::mutex> lk(mu_);
    auto &ms = maps_[map_instance_id];
    ms.map_instance_id = map_instance_id;
    ms.spawned = true;
    if (static_data)
        ms.static_data = static_data;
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
    m.ai_state = MonsterAiState::IdlePatrol;
    m.state_seq = 1;
    const uint64_t id = m.monster_id;
    ms.monsters[id] = std::move(m);
    return id;
}

bool CombatWorld::InspectMonsterForTest(uint64_t map_instance_id, uint64_t monster_id,
                                        MonsterAiState *state_out, MonsterSnapshot *snap_out,
                                        uint64_t *target_player_out) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto mit = maps_.find(map_instance_id);
    if (mit == maps_.end())
        return false;
    auto it = mit->second.monsters.find(monster_id);
    if (it == mit->second.monsters.end())
        return false;
    if (state_out)
        *state_out = it->second.ai_state;
    if (snap_out)
        *snap_out = ToSnapshot(it->second);
    if (target_player_out)
        *target_player_out = it->second.target_player_id;
    return true;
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

void CombatWorld::OnPlayerRespawn(uint64_t map_instance_id, uint64_t player_id) {
    if (player_id == 0)
        return;
    std::lock_guard<std::mutex> lk(mu_);
    player_buffs_.erase(player_id);
    if (map_instance_id != 0) {
        auto mit = maps_.find(map_instance_id);
        if (mit != maps_.end()) {
            for (auto &kv : mit->second.monsters)
                kv.second.threat.erase(player_id);
        }
    }
}

void CombatWorld::ClearPlayerBuffs(uint64_t player_id) {
    if (player_id == 0)
        return;
    std::lock_guard<std::mutex> lk(mu_);
    player_buffs_.erase(player_id);
}

void CombatWorld::OnPlayerLeaveMap(uint64_t map_instance_id, uint64_t player_id) {
    if (player_id == 0)
        return;
    std::lock_guard<std::mutex> lk(mu_);
    if (map_instance_id != 0) {
        auto mit = maps_.find(map_instance_id);
        if (mit != maps_.end()) {
            for (auto &kv : mit->second.monsters)
                kv.second.threat.erase(player_id);
        }
    }
}

}  // namespace combat
