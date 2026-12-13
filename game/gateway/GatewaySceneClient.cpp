/**
 * @file GatewaySceneClient.cpp
 * @brief GatewaySceneClient 实现：场景/分线/副本调度与玩家跨服迁移路由 RPC 封装。
 */
#include "GatewaySceneClient.h"

#include "GatewayAuthClients.h"
#include "GatewayRpcCall.h"

GatewaySceneClient &GatewaySceneClient::Instance() {
    static GatewaySceneClient g;
    return g;
}

bool GatewaySceneClient::ready() const { return GatewayAuthClients::Instance().ready(); }

/** 开启玩家跨 Logic 迁移。 */
bool GatewaySceneClient::BeginPlayerTransfer(const sess::BeginPlayerTransferRequest &req,
                                             sess::BeginPlayerTransferResponse *rsp) {
    return gateway_rpc::CallSessionOnce(&sess::SessionService_Stub::BeginPlayerTransfer, req, rsp);
}

/** 提交玩家跨 Logic 迁移。 */
bool GatewaySceneClient::CommitPlayerTransfer(const sess::CommitPlayerTransferRequest &req,
                                              sess::CommitPlayerTransferResponse *rsp) {
    return gateway_rpc::CallSessionOnce(&sess::SessionService_Stub::CommitPlayerTransfer, req, rsp);
}

/** 中止玩家跨 Logic 迁移。 */
bool GatewaySceneClient::AbortPlayerTransfer(const sess::AbortPlayerTransferRequest &req,
                                             sess::AbortPlayerTransferResponse *rsp) {
    return gateway_rpc::CallSessionOnce(&sess::SessionService_Stub::AbortPlayerTransfer, req, rsp);
}

/** 查询玩家当前权威路由（所在 GameLogic 与场景实例）。 */
bool GatewaySceneClient::GetPlayerRoute(const sess::GetPlayerRouteRequest &req,
                                        sess::GetPlayerRouteResponse *rsp) {
    return gateway_rpc::CallSessionOnce(&sess::SessionService_Stub::GetPlayerRoute, req, rsp);
}

/** 更新玩家权威路由；同时校验传输成功与业务 `rsp->ok()`。 */
bool GatewaySceneClient::UpdatePlayerRoute(const sess::UpdatePlayerRouteRequest &req,
                                           sess::UpdatePlayerRouteResponse *rsp) {
    return gateway_rpc::CallSessionOnce(&sess::SessionService_Stub::UpdatePlayerRoute, req, rsp) &&
           rsp->ok();
}

/** 解析或按需创建目标场景实例（LINE / DUNGEON）。 */
bool GatewaySceneClient::ResolveOrCreateMap(const sess::ResolveOrCreateMapRequest &req,
                                            sess::ResolveOrCreateMapResponse *rsp) {
    return gateway_rpc::CallSessionOnce(&sess::SessionService_Stub::ResolveOrCreateMap, req, rsp);
}

/** 查询指定地图下的可用分线列表。 */
bool GatewaySceneClient::QueryMapLines(const sess::QueryMapLinesRequest &req,
                                       sess::QueryMapLinesResponse *rsp) {
    return gateway_rpc::CallSessionOnce(&sess::SessionService_Stub::QueryMapLines, req, rsp);
}

/** 创建副本实例。 */
bool GatewaySceneClient::CreateDungeon(const sess::CreateDungeonRequest &req,
                                       sess::CreateDungeonResponse *rsp) {
    return gateway_rpc::CallSessionOnce(&sess::SessionService_Stub::CreateDungeon, req, rsp);
}

/** 请求切换分线。 */
bool GatewaySceneClient::SwitchLine(const sess::SwitchLineRequest &req,
                                    sess::SwitchLineResponse *rsp) {
    return gateway_rpc::CallSessionOnce(&sess::SessionService_Stub::SwitchLine, req, rsp);
}

/** 目标场景满员时加入排队队列。 */
bool GatewaySceneClient::EnqueueMap(const sess::EnqueueMapRequest &req,
                                    sess::EnqueueMapResponse *rsp) {
    return gateway_rpc::CallSessionOnce(&sess::SessionService_Stub::EnqueueMap, req, rsp);
}
