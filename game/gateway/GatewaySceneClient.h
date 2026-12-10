#pragma once

/**
 * @file GatewaySceneClient.h
 * @brief Gateway 侧场景调度、分线/副本与玩家跨服迁移路由客户端。
 *
 * 当前由 SessionService 同进程托管（PlacementStore / SessionStore），本客户端将场景与路由 RPC
 * 从会话生命周期（GatewaySessionClient）中分离出来，便于阅读与未来拆出独立 SceneRouter 服务。
 */
#include "session.pb.h"

/** Gateway -> 场景调度与玩家路由客户端单例。 */
class GatewaySceneClient {
public:
    static GatewaySceneClient &Instance();

    /** 底层 Session/SceneRouter Channel 是否已就绪。 */
    bool ready() const;

    // ---- 玩家跨服迁移与权威路由 ----

    /** 开启玩家跨 Logic 迁移事务（锁定源/目标路由与 transfer_id）。 */
    bool BeginPlayerTransfer(const sess::BeginPlayerTransferRequest &req,
                             sess::BeginPlayerTransferResponse *rsp);
    /** 提交玩家跨 Logic 迁移，权威路由切换到目标节点。 */
    bool CommitPlayerTransfer(const sess::CommitPlayerTransferRequest &req,
                              sess::CommitPlayerTransferResponse *rsp);
    /** 中止玩家跨 Logic 迁移，回滚迁移状态。 */
    bool AbortPlayerTransfer(const sess::AbortPlayerTransferRequest &req,
                             sess::AbortPlayerTransferResponse *rsp);
    /** 查询玩家当前的权威 Logic 与地图路由信息。 */
    bool GetPlayerRoute(const sess::GetPlayerRouteRequest &req, sess::GetPlayerRouteResponse *rsp);
    /** 更新玩家路由（同时校验 RPC 成功与 `rsp->ok()`）。 */
    bool UpdatePlayerRoute(const sess::UpdatePlayerRouteRequest &req,
                           sess::UpdatePlayerRouteResponse *rsp);

    // ---- 场景 / 分线 / 副本调度 ----

    /** 解析已有目标场景或按需创建新地图实例（LINE / DUNGEON）。 */
    bool ResolveOrCreateMap(const sess::ResolveOrCreateMapRequest &req,
                            sess::ResolveOrCreateMapResponse *rsp);
    /** 查询指定地图的所有分线及其负载情况。 */
    bool QueryMapLines(const sess::QueryMapLinesRequest &req, sess::QueryMapLinesResponse *rsp);
    /** 创建副本实例并返回承载它的目标 Logic 与 map_instance_id。 */
    bool CreateDungeon(const sess::CreateDungeonRequest &req, sess::CreateDungeonResponse *rsp);
    /** 请求切换分线。 */
    bool SwitchLine(const sess::SwitchLineRequest &req, sess::SwitchLineResponse *rsp);
    /** 场景满员时将玩家加入目标地图排队队列。 */
    bool EnqueueMap(const sess::EnqueueMapRequest &req, sess::EnqueueMapResponse *rsp);

private:
    GatewaySceneClient() = default;
};
