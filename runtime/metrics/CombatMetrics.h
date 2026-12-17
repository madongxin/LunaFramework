#pragma once

#include <atomic>
#include <ostream>
#include <cstdint>

// 每个进程独立累计，不附带玩家 ID 或地图 ID。只用于观测，不参与同步和玩法判定。
namespace combat_metrics {
inline std::atomic<uint64_t> skill_requests{0};
inline std::atomic<uint64_t> skill_success{0};
inline std::atomic<uint64_t> skill_rejected{0};
inline std::atomic<uint64_t> skill_damage_events{0};
inline std::atomic<uint64_t> cast_recipients{0};
inline std::atomic<uint64_t> damage_recipients{0};
inline std::atomic<uint64_t> ticks{0};
inline std::atomic<uint64_t> tick_microseconds{0};
// 按目标与动作分组，分母是事件数，分子是选中的收件人数，不代表网关已写出。
struct BuffStats {
    std::atomic<uint64_t> events{0};
    std::atomic<uint64_t> recipients{0};
};
inline BuffStats buff[2][3]{};
inline void NoteBuff(bool monster, bool active, bool refreshed, uint64_t recipients) {
    auto &row = buff[monster][active ? (refreshed ? 1 : 0) : 2];
    row.events.fetch_add(1, std::memory_order_relaxed);
    row.recipients.fetch_add(recipients, std::memory_order_relaxed);
}
inline void ExportBuff(std::ostream &os) {
    constexpr const char *actions[] = {"apply", "refresh", "remove"};
    for (bool fanout : {false, true}) {
        const char *key = fanout ? "lunaserver_combat_buff_recipients_total"
                                 : "lunaserver_combat_buff_events_total";
        os << "# HELP " << key << (fanout ? " Selected recipients." : " Buff events on occupied maps.")
           << "\n# TYPE " << key << " counter\n";
        for (int m = 0; m < 2; ++m) {
            for (int i = 0; i < 3; ++i) {
                const auto &row = buff[m][i];
                os << key << "{target=\"" << (m ? "monster" : "player")
                   << "\",action=\"" << actions[i] << "\"} "
                   << (fanout ? row.recipients : row.events).load(std::memory_order_relaxed) << '\n';
            }
        }
    }
}
}  // namespace combat_metrics
