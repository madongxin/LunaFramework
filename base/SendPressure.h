#pragma once

#include <atomic>
#include <cstdint>
#include <ostream>

// socket 写入尝试和 PushBatch 消息分别计数，重试可能产生多次写入尝试，不能相加。
namespace send_pressure {
enum Reason { ParkedBulk, NormalCap, UrgentCap, MoveCap, ControlCap, BufferLimit,
              WriteError, Count };
inline constexpr const char *names[] = {"parked_bulk", "normal_cap", "urgent_cap", "move_cap",
                                        "control_cap", "buffer_limit", "write_error"};
static_assert(sizeof(names) / sizeof(*names) == Count);
inline std::atomic<uint64_t> attempts[Count]{};
inline std::atomic<uint64_t> rejects[4]{};
inline std::atomic<uint64_t> combat_drop_move_rescue{0};
inline std::atomic<uint64_t> combat_push_write_fail{0};

inline bool Refuse(Reason reason) {
    attempts[reason].fetch_add(1, std::memory_order_relaxed);
    return false;
}

inline void Reject(bool reliable, bool aoi) {
    rejects[(reliable ? 2 : 0) + (aoi ? 1 : 0)].fetch_add(1, std::memory_order_relaxed);
}

/** 战斗推送写失败后，通过淘汰同连接队列内旧 MOVE 帧成功补救的次数。 */
inline void NoteCombatDropMoveRescue(uint64_t dropped_moves = 1) {
    combat_drop_move_rescue.fetch_add(dropped_moves, std::memory_order_relaxed);
}

/** 非可靠战斗表现推送（batchable）最终写出失败计数，与普通 RPC 回包失败解耦观测。 */
inline void NoteCombatPushWriteFail() {
    combat_push_write_fail.fetch_add(1, std::memory_order_relaxed);
}

inline void Export(std::ostream &os) {
    os << "# HELP lunaserver_socket_refused_total TCP send attempts refused at the write site.\n"
          "# TYPE lunaserver_socket_refused_total counter\n";
    for (int i = 0; i < Count; ++i)
        os << "lunaserver_socket_refused_total{reason=\"" << names[i] << "\"} "
           << attempts[i].load(std::memory_order_relaxed) << "\n";
    os << "# HELP lunaserver_gateway_push_rejected_total Rejected PushBatch items on gateway.\n"
          "# TYPE lunaserver_gateway_push_rejected_total counter\n";
    for (int i = 0; i < 4; ++i)
        os << "lunaserver_gateway_push_rejected_total{reliable=\"" << (i >> 1)
           << "\",aoi=\"" << (i & 1) << "\"} " << rejects[i].load(std::memory_order_relaxed) << "\n";
    os << "# HELP lunaserver_gateway_combat_drop_move_rescue_total Queued MOVE frames evicted to rescue a combat push write.\n"
          "# TYPE lunaserver_gateway_combat_drop_move_rescue_total counter\n"
       << "lunaserver_gateway_combat_drop_move_rescue_total "
       << combat_drop_move_rescue.load(std::memory_order_relaxed) << "\n";
    os << "# HELP lunaserver_gateway_combat_push_write_fail_total Unreliable combat push writes failed after bounded fallback.\n"
          "# TYPE lunaserver_gateway_combat_push_write_fail_total counter\n"
       << "lunaserver_gateway_combat_push_write_fail_total "
       << combat_push_write_fail.load(std::memory_order_relaxed) << "\n";
}
}  // namespace send_pressure
