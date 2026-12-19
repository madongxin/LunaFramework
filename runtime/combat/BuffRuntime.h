#pragma once

/**
 * @file BuffRuntime.h
 * @brief Buff 施加/刷新、护盾吸收、移速修正与周期 DOT 结算
 */

#include "CombatTypes.h"
#include "ConfigTableCenter.h"

#include <cstdint>
#include <string>
#include <vector>

namespace combat {

struct BuffDotTick {
    uint32_t buff_id = 0;
    uint64_t caster_id = 0;
    EntityKind caster_kind = EntityKind::Player;
    float raw_damage = 0.0f;
    std::string damage_type = "MAGICAL";
};

// 仅怪物 Buff 移除事件需要保留施法玩家。原有玩家路径仍可只收集 ID。
struct RemovedBuff {
    uint32_t id;
    uint64_t caster_player;
};

class BuffRuntime {
public:
    /** 施加或刷新同 ID Buff（不叠层，重置到期时间与护盾值）。仅刷新已有条目时返回 true。 */
    static bool ApplyOrRefresh(std::vector<ActiveBuff> *buffs, const BuffTableRow &tpl,
                               uint64_t caster_id, EntityKind caster_kind, int64_t now_ms,
                               int64_t *expire_at_out = nullptr);

    /**
     * 使用 SHIELD 类 Buff 吸收伤害，返回剩余未吸收伤害。
     * 护盾耗尽时会移除该 Buff 并将 buff_id 追加到 depleted_buff_ids。
     */
    static int32_t AbsorbShield(std::vector<ActiveBuff> *buffs, int32_t incoming_damage,
                                int32_t *absorbed_out,
                                std::vector<uint32_t> *depleted_buff_ids = nullptr,
                                std::vector<RemovedBuff> *removed = nullptr);

    /** 计算所有 MOVE_SPEED_MOD Buff 叠加后的移速倍率（下限 0.2，上限 2.5）。 */
    static float MoveSpeedMultiplier(const std::vector<ActiveBuff> &buffs);

    /** 将生效中的 STAT_BUFF（如 1004 鹰眼）叠加到局部战斗属性副本，不污染持久档。 */
    static void ApplyCombatStatBuffs(const std::vector<ActiveBuff> &buffs, CombatStats *stats);

    /** 是否处于 STUN 控制态（禁止施法）。 */
    static bool HasStun(const std::vector<ActiveBuff> &buffs);

    /** 推进 Buff 周期：触发到点的 DOT 并移除已过期 Buff。 */
    static void Tick(std::vector<ActiveBuff> *buffs, int64_t now_ms,
                     std::vector<BuffDotTick> *dot_ticks,
                     std::vector<uint32_t> *expired_buff_ids,
                                std::vector<RemovedBuff> *removed = nullptr);
};

}  // namespace combat
