#pragma once

/**
 * @file CombatWorld.h
 * @brief 按 map_instance_id 管理的权威战斗世界：刷怪、玩家施法、怪物 AI、Boss 红圈预警、Buff 与重生
 *
 * 约束：
 * - 不反向依赖 game/；不直接做网络/DB IO。
 * - 所有需要广播给客户端或回写 GameLogic 的事件通过 CombatTickOutput 返回，由上层在锁外派发。
 */

#include "CombatTypes.h"
#include "ConfigTableCenter.h"
#include "MapStaticData.h"
#include "MonsterAiFsm.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

namespace combat {

struct MonsterRuntimeState {
    uint64_t monster_id = 0;
    uint32_t template_id = 0;
    uint32_t spawn_id = 0;
    uint64_t map_instance_id = 0;
    std::string name;
    bool is_boss = false;

    float spawn_x = 0.0f;
    float spawn_y = 0.0f;
    float spawn_z = 0.0f;
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float yaw = 0.0f;
    float vx = 0.0f;
    float vz = 0.0f;
    float patrol_radius = 4.0f;

    int32_t hp = 100;
    int32_t max_hp = 100;
    int32_t attack = 10;
    int32_t spell_power = 0;
    int32_t defense = 0;
    int32_t magic_resistance = 0;
    float move_speed = 5.0f;
    float aggro_radius = 8.0f;
    float leash_radius = 22.0f;
    float attack_range = 2.4f;
    int32_t attack_cooldown_ms = 1600;
    uint32_t basic_skill_id = 0;
    uint32_t special_skill_id = 0;
    int32_t special_cooldown_ms = 0;
    int32_t respawn_sec = 15;
    int32_t loot_top_n = 1;

    bool alive = true;
    MonsterAiState ai_state = MonsterAiState::IdlePatrol;
    uint64_t target_player_id = 0;
    int64_t attack_cd_until_ms = 0;
    int64_t special_cd_until_ms = 0;
    int64_t cast_until_ms = 0;
    int64_t next_patrol_ms = 0;
    bool has_patrol_target = false;
    float patrol_x = 0.0f;
    float patrol_z = 0.0f;

    int64_t corpse_leave_at_ms = 0;
    int64_t respawn_at_ms = 0;
    uint64_t state_seq = 1;
    int64_t last_move_ms = 0;

    std::unordered_map<uint64_t, int64_t> threat;
    std::vector<ActiveBuff> buffs;
};

struct SkillCastInput {
    uint64_t map_instance_id = 0;
    uint64_t player_id = 0;
    uint32_t skill_id = 0;
    uint64_t target_entity_id = 0;
    float origin_x = 0.0f;
    float origin_z = 0.0f;
    float yaw_deg = 0.0f;
    float target_x = 0.0f;
    float target_z = 0.0f;
    bool has_explicit_target_pos = false;
    int64_t now_ms = 0;
};

class CombatWorld {
public:
    static CombatWorld &Instance();

    /** 若该地图实例尚未刷怪，按 spawns.json 刷新该模板地图的所有刷怪点（幂等）。 */
    size_t EnsureMapSpawned(uint64_t map_instance_id, uint64_t map_template_id,
                            const std::shared_ptr<const MapStaticData> &static_data,
                            const std::shared_ptr<const ConfigTableSnapshot> &cfg);

    /** 卸载已关闭地图实例的怪物与战斗状态。 */
    void UnloadMap(uint64_t map_instance_id);

    /** 获取该地图实例当前存活怪物快照，供 EnterMap / FullSnapshot 下发。 */
    void ListLiveMonsters(uint64_t map_instance_id, std::vector<MonsterSnapshot> *out) const;

    /** 玩家复活或离开地图时清理其 Buff 与怪物仇恨。 */
    void OnPlayerRespawn(uint64_t map_instance_id, uint64_t player_id);
    void OnPlayerLeaveMap(uint64_t map_instance_id, uint64_t player_id);
    /** 切职时清理玩家身上的职业自增益 Buff（不影响怪物仇恨）。 */
    void ClearPlayerBuffs(uint64_t player_id);

    /**
     * 权威玩家技能施放与命中结算：
     * - 校验存活与法力；扣减 caster_stats->mp；
     * - 执行几何命中、伤害/暴击/护盾吸收、Buff 施加、仇恨拉取、死亡与掉落。
     */
    bool CastPlayerSkill(const SkillCastInput &in, CombatStats *caster_stats,
                         const std::shared_ptr<const ConfigTableSnapshot> &cfg,
                         CombatTickOutput *out, std::string *err_code, int32_t *out_cd_ms);

    /** 定时驱动（带各地图存活玩家视图）：推进玩家 Buff DOT、Boss 红圈结算、怪物 AI 与重生。 */
    void Tick(int64_t now_ms,
              const std::unordered_map<uint64_t, std::vector<PlayerCombatView>> &players_by_map,
              const std::shared_ptr<const ConfigTableSnapshot> &cfg,
              std::vector<CombatTickOutput> *out_per_map);

    /** 无玩家视图兼容重载（主要供无 AI 场景或已有单测调用）。 */
    void Tick(int64_t now_ms, const std::shared_ptr<const ConfigTableSnapshot> &cfg,
              std::vector<CombatTickOutput> *out_per_map);

    /** 单测辅助：重置所有战斗世界状态。 */
    void ResetForTest();

    /** 单测辅助：固定 RNG 种子，使暴击与掉落可预测。 */
    void SetDeterministicSeedForTest(uint64_t seed);

    /** 单测辅助：在指定地图手动刷一只怪物并返回 monster_id。 */
    uint64_t SpawnMonsterForTest(uint64_t map_instance_id, const MonsterTableRow &tpl, float x,
                                 float y, float z, float yaw = 0.0f,
                                 const std::shared_ptr<const MapStaticData> &static_data = nullptr);

    /** 单测辅助：查询怪物当前 AI 状态、快照与仇恨目标。 */
    bool InspectMonsterForTest(uint64_t map_instance_id, uint64_t monster_id,
                               MonsterAiState *state_out, MonsterSnapshot *snap_out,
                               uint64_t *target_player_out = nullptr) const;

private:
    CombatWorld();

    struct MapCombatState {
        uint64_t map_instance_id = 0;
        uint64_t map_template_id = 0;
        bool spawned = false;
        int64_t last_tick_ms = 0;
        std::shared_ptr<const MapStaticData> static_data;
        std::unordered_map<uint64_t, MonsterRuntimeState> monsters;
        std::vector<PendingTelegraph> pending_telegraphs;
    };

    static MonsterSnapshot ToSnapshot(const MonsterRuntimeState &m);
    static CombatStats MonsterCombatStats(const MonsterRuntimeState &m);
    void HandleMonsterKilledLocked(MonsterRuntimeState *m, uint64_t killer_player_id,
                                   int64_t now_ms,
                                   const std::shared_ptr<const ConfigTableSnapshot> &cfg,
                                   CombatTickOutput *out);
    void ResolveDueTelegraphsLocked(MapCombatState *ms, int64_t now_ms,
                                    const std::shared_ptr<const ConfigTableSnapshot> &cfg,
                                    std::unordered_map<uint64_t, PlayerCombatView> *players,
                                    CombatTickOutput *out);
    void TickPlayerBuffsLocked(int64_t now_ms,
                               std::unordered_map<uint64_t, PlayerCombatView> *players,
                               CombatTickOutput *out);
    float NextRand01Locked();
    uint32_t NextRandRangeLocked(uint32_t min_v, uint32_t max_v);

    mutable std::mutex mu_;
    std::unordered_map<uint64_t, MapCombatState> maps_;
    std::unordered_map<uint64_t, std::vector<ActiveBuff>> player_buffs_;
    uint64_t next_monster_id_ = kMonsterEntityIdBase + 1;
    uint64_t next_kill_seq_ = 1;
    uint64_t next_telegraph_id_ = 1;
    std::mt19937_64 rng_;
};

}  // namespace combat
