#pragma once

#include "SessionHandle.h"

namespace gateway {
// 重连会推进玩家路由版本，地图 Placement 的版本可能仍停留在进图时的值。
// 只有离开同一实例、同一 Owner、同一代次时才保留会话的较新版本。
// 不把旧会话的版本借给新 Owner，也不改变 Placement 查询及失败处理。
inline void PreserveLeaveRouteVersion(const SessionHandle &bound, SessionHandle &resolved) {
    if (bound.map_instance_id != 0 && bound.map_instance_id == resolved.map_instance_id &&
        bound.owner_epoch != 0 && bound.owner_epoch == resolved.owner_epoch &&
        !bound.gamelogic_instance_id.empty() &&
        bound.gamelogic_instance_id == resolved.gamelogic_instance_id &&
        bound.route_version > resolved.route_version)
        resolved.route_version = bound.route_version;
}
}  // namespace gateway
