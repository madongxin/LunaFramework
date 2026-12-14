#pragma once

/**
 * @brief 网关移动槽内部状态。仅供合帧、写出和连接排空回调使用。
 */

#include "AoiMoveCoalesceLedger.h"
#include "AoiOutboundOrder.h"
#include "SlowClientPolicy.h"
#include "game.pb.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

class EventLoop;
class TcpConnection;

namespace game_tcp_gateway_internal {

// 一条连接上的移动推送只留每个实体的最新位置，并且最多每 200ms 写出一帧。
// 否则 100 人挤在同一视野时，每次移动都会往这条连接的事件循环里排一个发送回调，
// 心跳和重连回包排在这些回调后面，要等整段队列跑完才能写到 socket。
struct MoveCoalesceSlot {
    std::mutex mu;                           ///< 保护本槽全部字段；写 socket 必须在锁外执行
    uint64_t map_instance_id = 0;            ///< 最近一次移动事件所属的地图实例 ID，打包 AoiDelta 时回填
    std::unordered_map<uint64_t, game::AoiEvent> by_entity;  ///< entity_id -> 最新一条纯 MOVE 事件（旧 seq 自动覆盖）
    AoiMoveCoalesceLedger ledger;            ///< 发送账本：跟踪每个实体的待发时长、出口字节预算与在途状态
    int64_t hold_since_ms = 0;               ///< 当前移动帧因缓冲拥塞被停放（held）的起始时间戳，0 表示未停放
    bool scheduled = false;                  ///< 是否已在连接的 EventLoop 上挂了 FlushMoveSlot，防重复排定时器
    bool commit_hooked = false;              ///< 是否已向 TcpConnection 注册过 latest_move_commit_callback（仅挂一次）
    bool viewer_known = false;               ///< 是否已观测到本连接观察者自身的最新坐标（用于近/远分层计算）
    float viewer_x = 0;                      ///< 观察者自身最近 X 坐标
    float viewer_z = 0;                      ///< 观察者自身最近 Z 坐标
    SlowClientTracker slow;                  ///< 慢客户端状态机：逐级触发 Degrade → ClearSlot → Close
    std::vector<game::AoiEvent> resync;      ///< ClearSlot 清空待发槽时暂存的实体位置，后续按需补发快照重同步
    AoiOutboundBooks books;                  ///< 记录已通知实体集合与 LEAVE 墓碑（防止迟到 MOVE 在 LEAVE 后复活）
    int64_t last_park_swap_ms = 0;           ///< 上一次因内核发送队列 >16KB 而置换停放移动帧的时间戳（1 秒节流）
};

int64_t SteadyMs();
void PublishHoldAge(uint64_t conn_id, uint64_t age);
void ObservePendingMoves(const MoveCoalesceSlot &slot, uint64_t conn_id, int64_t now);
void EraseMoveSlot(uint64_t conn_id);
std::shared_ptr<MoveCoalesceSlot> FindMoveSlot(uint64_t conn_id);
void QueueFlushMove(EventLoop *loop, const std::shared_ptr<MoveCoalesceSlot> &slot,
                    const std::weak_ptr<TcpConnection> &weak, uint64_t conn_id);

}  // namespace game_tcp_gateway_internal
