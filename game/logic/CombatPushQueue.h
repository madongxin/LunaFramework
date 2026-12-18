#pragma once

/**
 * @file CombatPushQueue.h
 * @brief GameLogic 战斗输出异步发送队列单例封装（按 map_instance_id 保序调用 GameLogicPush::PushGrouped）。
 */

#include "CombatMetrics.h"
#include "GameLogicPush.h"
#include "OrderedPushQueue.h"

#include <cstdlib>
#include <utility>
#include <vector>

namespace gamelogic_internal {

class CombatPushQueue {
public:
    using Items = std::vector<GameLogicPush::GatewayPushItem>;

    static CombatPushQueue &Instance() {
        static CombatPushQueue q;
        return q;
    }

    void Start(int lanes = 0, size_t max_pending_per_lane = 1024) {
        if (lanes <= 0) {
            lanes = 2;
            if (const char *env = std::getenv("LUNASERVER_COMBAT_PUSH_LANES")) {
                const int v = std::atoi(env);
                if (v >= 1 && v <= 8)
                    lanes = v;
            }
        }
        queue_.Start(lanes, max_pending_per_lane, [](Items items) {
            combat_metrics::Scope push_time(combat_metrics::GroupedPush);
            GameLogicPush::PushGrouped(std::move(items));
        });
    }

    void Stop() { queue_.Stop(); }

    bool running() const { return queue_.running(); }

    /**
     * @brief 提交战斗输出批次；若未启动队列或处于单测 observer 模式则同步发送。
     */
    bool Submit(uint64_t map_instance_id, Items items, bool force_sync = false) {
        if (items.empty())
            return true;
        if (force_sync || !queue_.running()) {
            combat_metrics::Scope push_time(combat_metrics::GroupedPush);
            GameLogicPush::PushGrouped(std::move(items));
            return true;
        }
        bool has_reliable = false;
        for (const auto &it : items) {
            if (it.reliable) {
                has_reliable = true;
                break;
            }
        }
        return queue_.Enqueue(map_instance_id, std::move(items), has_reliable, false);
    }

private:
    CombatPushQueue() = default;
    combat::OrderedPushQueue<GameLogicPush::GatewayPushItem> queue_;
};

}  // namespace gamelogic_internal
