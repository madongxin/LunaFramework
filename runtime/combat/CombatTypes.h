#pragma once

/**
 * @file CombatTypes.h
 * @brief 权威战斗与怪物运行时核心数据结构（无 game/ 反向依赖）
 */

#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace combat {

enum class EntityKind : uint32_t {
    Player = 0,
    Monster = 1,
};

enum class MonsterAiState : uint8_t {
    IdlePatrol = 0,
    Chase = 1,
    Attack = 2,
    CastTelegraph = 3,
    Return = 4,
    Dead = 5,
};

/** 怪物运行时实体 ID 起始号段，与玩家 ID 完全隔离，避免 AOI 键冲突。 */
constexpr uint64_t kMonsterEntityIdBase = 1000000000ULL;

inline bool IsMonsterEntityId(uint64_t entity_id) {
    return entity_id >= kMonsterEntityIdBase;
}

struct CombatStats {
    int32_t hp = 100;
    int32_t max_hp = 100;
    int32_t mp = 100;
    int32_t max_mp = 100;
    int32_t attack = 10;
    int32_t spell_power = 10;
    int32_t defense = 5;
    int32_t magic_resistance = 5;
    float crit_chance = 0.05f;
    float crit_damage = 1.5f;
    float move_speed = 10.0f;
    float attack_speed = 1.0f;
    bool alive = true;
};

/** GameLogic 传入 CombatWorld::Tick 的只读玩家状态视图。 */
struct PlayerCombatView {
    uint64_t player_id = 0;
    float x = 0.0f;
    float z = 0.0f;
    CombatStats stats;
};

/** CombatWorld 输出给 GameLogic 回写玩家内存画像的权威血量变更。 */
struct PlayerHpDelta {
    uint64_t player_id = 0;
    int32_t new_hp = 0;
    bool killed = false;
    int64_t combat_ms = 0;
};

struct DamageCalcResult {
    int32_t final_damage = 0;
    int32_t shield_absorbed = 0;
    bool is_crit = false;
};

struct ActiveBuff {
    uint32_t buff_id = 0;
    std::string kind;           // MOVE_SPEED_MOD | DOT | SHIELD
    std::string damage_type;    // PHYSICAL | MAGICAL
    float value = 0.0f;
    float crit_chance_add = 0.0f;
    float attack_pct = 0.0f;
    float shield_remaining = 0.0f;
    int64_t expire_at_ms = 0;
    int32_t tick_interval_ms = 0;
    int64_t next_tick_ms = 0;
    uint64_t caster_id = 0;
    EntityKind caster_kind = EntityKind::Player;
};

struct MonsterSnapshot {
    uint64_t monster_id = 0;
    uint32_t template_id = 0;
    std::string name;
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float yaw = 0.0f;
    float vx = 0.0f;
    float vz = 0.0f;
    int32_t hp = 0;
    int32_t max_hp = 0;
    uint64_t state_seq = 0;
    int64_t move_start_ms = 0;
    std::string life_state = "ALIVE";
};

struct MonsterAoiEvent {
    int32_t op = 0;  // 1=ENTER 2=MOVE 3=LEAVE
    MonsterSnapshot snapshot;
    int64_t server_time_ms = 0;
};

struct CombatSkillCastEvent {
    uint64_t caster_id = 0;
    EntityKind caster_kind = EntityKind::Player;
    uint32_t skill_id = 0;
    uint64_t target_entity_id = 0;
    float origin_x = 0.0f;
    float origin_z = 0.0f;
    float target_x = 0.0f;
    float target_z = 0.0f;
    float yaw = 0.0f;
    int64_t server_time_ms = 0;
};

struct CombatDamageEvent {
    uint64_t attacker_id = 0;
    EntityKind attacker_kind = EntityKind::Player;
    uint64_t target_id = 0;
    EntityKind target_kind = EntityKind::Monster;
    uint32_t skill_id = 0;
    int32_t damage = 0;
    bool is_crit = false;
    int32_t shield_absorbed = 0;
    int32_t target_hp = 0;
    int32_t target_max_hp = 0;
    bool target_killed = false;
    int64_t server_time_ms = 0;
};

struct CombatBuffEvent {
    uint64_t target_id = 0;
    EntityKind target_kind = EntityKind::Monster;
    uint32_t buff_id = 0;
    bool active = true;
    int64_t expire_at_ms = 0;
    int64_t server_time_ms = 0;
    bool refreshed = false;  // 仅用于统计，不写入客户端协议。
    // 锁内复制事件发生时的位置，派发时怪物可能已死亡或归位。
    float monster_x = 0, monster_z = 0;
    uint64_t caster_player = 0;

    bool VisibleTo(uint64_t player, float x, float z, float range_sq) const {
        const float dx = monster_x - x, dz = monster_z - z;
        return (caster_player != 0 && player == caster_player) || dx * dx + dz * dz <= range_sq;
    }
};

struct CombatTelegraphEvent {
    uint64_t telegraph_id = 0;
    uint64_t caster_id = 0;
    uint32_t skill_id = 0;
    float center_x = 0.0f;
    float center_z = 0.0f;
    float radius = 0.0f;
    int64_t trigger_at_ms = 0;
    int64_t server_time_ms = 0;
};

struct CombatLootEvent {
    uint64_t monster_id = 0;
    uint32_t template_id = 0;
    uint64_t kill_seq = 0;
    uint64_t player_id = 0;
    std::vector<std::pair<uint32_t, uint32_t>> items;  // (item_id, count)
};

struct CombatTickOutput {
    uint64_t map_instance_id = 0;
    std::vector<CombatSkillCastEvent> casts;
    std::vector<CombatDamageEvent> damages;
    std::vector<CombatBuffEvent> buffs;
    std::vector<CombatTelegraphEvent> telegraphs;
    std::vector<CombatLootEvent> loots;
    std::vector<MonsterAoiEvent> monster_aoi;
    std::vector<PlayerHpDelta> player_hp_deltas;

    bool Empty() const {
        return casts.empty() && damages.empty() && buffs.empty() && telegraphs.empty() &&
               loots.empty() && monster_aoi.empty() && player_hp_deltas.empty();
    }
};

}  // namespace combat
