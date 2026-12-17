#pragma once

#include "GameLogicPush.h"

#include <functional>
#include <utility>
#include <vector>

namespace gamelogic_internal {

// 仅存活于一次 EmitCombatOutput。路由与逐项准入仍由 PushGrouped 负责。
// 限制新增的聚合规模，单个事件已有的收件人列表不拆分。
class CombatPushBatch {
public:
    using Items = std::vector<GameLogicPush::GatewayPushItem>;
    using Send = std::function<void(Items)>;

    CombatPushBatch(bool enabled, Send send) : enabled_(enabled), send_(std::move(send)) {}

    void Append(Items items) {
        size_t bytes = 0;
        for (const auto &item : items) {
            if (!enabled_ || item.reliable || item.coalescable) {
                Flush();
                send_(std::move(items));
                return;
            }
            bytes += item.payload.size();
        }
        if (pending_.size() + items.size() > 64 || bytes_ + bytes > 65536)
            Flush();
        if (items.size() >= 64 || bytes >= 65536) {
            send_(std::move(items));
            return;
        }
        bytes_ += bytes;
        if (pending_.empty())
            pending_.swap(items);
        else
            for (auto &item : items)
                pending_.push_back(std::move(item));
    }

    void Flush() {
        if (pending_.empty())
            return;
        Items out;
        pending_.swap(out);
        bytes_ = 0;
        send_(std::move(out));
    }

private:
    bool enabled_;
    Send send_;
    Items pending_;
    size_t bytes_ = 0;
};

}  // namespace gamelogic_internal
