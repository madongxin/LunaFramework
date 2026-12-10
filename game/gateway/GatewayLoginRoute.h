#pragma once

/**
 * @file GatewayLoginRoute.h
 * @brief Login/Reconnect 编排成功后的路由与可靠 Push 补发载荷
 *
 * 不依赖 brpc 头，便于 Gateway 与单测共享。
 * 含权威 Logic/map/epoch/route_version，以及重连后按序补发的 pending_push_payloads
 *（已是可直接 Send 的 GameResponse body 或帧载荷，视调用约定）。
 */

#include <cstdint>
#include <string>
#include <vector>

namespace gameproto {

/** Gateway 登录/重连成功后的粘性路由与补发上下文。 */
struct GatewayLoginRoute {
    /** 玩家全局唯一 ID。 */
    uint64_t player_id = 0;
    /** 本次在线会话 ID（由 SessionService 签发）。 */
    std::string session_id;
    /** 租约/防脑裂隔离令牌（写 Session 与转发 GameLogic 均需携带校验）。 */
    std::string fence_token;
    /** 单调递增的会话代次，用于区分顶号或重连前后的新旧连接。 */
    uint64_t generation = 0;
    /** 当前承载该玩家的权威 GameLogic 实例 ID。 */
    std::string gamelogic_instance_id;
    /** 玩家当前所在场景实例 ID（0 表示尚未进入具体地图）。 */
    uint64_t map_instance_id = 0;
    /** 场景归属代次（防止跨服切图或实例重建后的过期路由生效）。 */
    uint64_t map_owner_epoch = 0;
    /** 玩家权威路由版本号（切图/迁移时递增，用于过滤乱序更新）。 */
    uint64_t route_version = 0;
    /** 可靠 Push 缺口过大时需先下发全量快照。 */
    bool need_full_snapshot = false;
    /** 客户端已确认或服务端最新可靠推送序号。 */
    uint64_t last_server_seq = 0;
    /** 重连成功且绑定后按序补发的可靠 Push 载荷。 */
    std::vector<std::string> pending_push_payloads;
};

}  // namespace gameproto
