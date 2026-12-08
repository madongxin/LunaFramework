#pragma once

/**
 * @file MonsterAiFsm.h
 * @brief 怪物 AI 状态机单步推进：巡逻、警戒拉仇恨、追击防穿墙、近远程反击、Boss 预警与脱战回血
 */

#include "CombatTypes.h"
#include "ConfigTableCenter.h"
#include "MapStaticData.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

namespace combat {

struct MonsterRuntimeState;

struct PendingTelegraph {
    uint64_t telegraph_id = 0;
    uint64_t caster_id = 0;
    uint32_t skill_id = 0;
    float center_x = 0.0f;
    float center_z = 0.0f;
    float radius = 4.5f;
    int64_t trigger_at_ms = 0;
};

struct MonsterAiTickContext {
    int64_t now_ms = 0;
    float dt_sec = 0.2f;
    const MapStaticData *static_data = nullptr;
    const ConfigTableSnapshot *cfg = nullptr;
    std::unordered_map<uint64_t, PlayerCombatView> *players = nullptr;
    std::unordered_map<uint64_t, std::vector<ActiveBuff>> *player_buffs = nullptr;
    std::vector<PendingTelegraph> *pending_telegraphs = nullptr;
    std::function<uint64_t()> alloc_telegraph_id;
    std::function<float()> next_rand_01;
    CombatTickOutput *out = nullptr;
};

class MonsterAiFsm {
public:
    /** 推进单只存活怪物的 AI 状态机一步。 */
    static void Step(MonsterRuntimeState *m, const MonsterAiTickContext &ctx);

    /** 根据当前怪物状态生成 AOI 快照。 */
    static MonsterSnapshot BuildSnapshot(const MonsterRuntimeState &m);

    /** 计算朝向角（对齐 Unity 左手系：yaw=0 朝 +Z，yaw=90 朝 +X）。 */
    static float YawTowardXz(float from_x, float from_z, float to_x, float to_z);

    /** 将怪物坐标沿目标方向推进最多 max_step 米，并复用 MapStaticData 校验可行走。 */
    static bool MoveTowardWalkable(MonsterRuntimeState *m, float target_x, float target_z,
                                   float speed, float dt_sec, const MapStaticData *static_data);
};

}  // namespace combat
