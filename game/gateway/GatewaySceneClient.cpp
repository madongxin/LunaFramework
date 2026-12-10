/**
 * @file GatewaySceneClient.cpp
 * @brief GatewaySceneClient 实现：场景/分线/副本调度与玩家跨服迁移路由 RPC 封装。
 */
#include "GatewaySceneClient.h"

#include "GatewayAuthClients.h"

#include <brpc/channel.h>

GatewaySceneClient &GatewaySceneClient::Instance() {
    static GatewaySceneClient g;
    return g;
}

bool GatewaySceneClient::ready() const { return GatewayAuthClients::Instance().ready(); }

/** 开启玩家跨 Logic 迁移。 */
bool GatewaySceneClient::BeginPlayerTransfer(const sess::BeginPlayerTransferRequest &req,
                                             sess::BeginPlayerTransferResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.BeginPlayerTransfer(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 提交玩家跨 Logic 迁移。 */
bool GatewaySceneClient::CommitPlayerTransfer(const sess::CommitPlayerTransferRequest &req,
                                              sess::CommitPlayerTransferResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.CommitPlayerTransfer(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 中止玩家跨 Logic 迁移。 */
bool GatewaySceneClient::AbortPlayerTransfer(const sess::AbortPlayerTransferRequest &req,
                                             sess::AbortPlayerTransferResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.AbortPlayerTransfer(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 查询玩家当前权威路由（所在 GameLogic 与场景实例）。 */
bool GatewaySceneClient::GetPlayerRoute(const sess::GetPlayerRouteRequest &req,
                                        sess::GetPlayerRouteResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.GetPlayerRoute(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 更新玩家权威路由；同时校验传输成功与业务 `rsp->ok()`。 */
bool GatewaySceneClient::UpdatePlayerRoute(const sess::UpdatePlayerRouteRequest &req,
                                           sess::UpdatePlayerRouteResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.UpdatePlayerRoute(&cntl, &req, rsp, nullptr);
    return !cntl.Failed() && rsp->ok();
}

/** 解析或按需创建目标场景实例（LINE / DUNGEON）。 */
bool GatewaySceneClient::ResolveOrCreateMap(const sess::ResolveOrCreateMapRequest &req,
                                            sess::ResolveOrCreateMapResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.ResolveOrCreateMap(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 查询指定地图下的可用分线列表。 */
bool GatewaySceneClient::QueryMapLines(const sess::QueryMapLinesRequest &req,
                                       sess::QueryMapLinesResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.QueryMapLines(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 创建副本实例。 */
bool GatewaySceneClient::CreateDungeon(const sess::CreateDungeonRequest &req,
                                       sess::CreateDungeonResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.CreateDungeon(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 请求切换分线。 */
bool GatewaySceneClient::SwitchLine(const sess::SwitchLineRequest &req,
                                    sess::SwitchLineResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.SwitchLine(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 目标场景满员时加入排队队列。 */
bool GatewaySceneClient::EnqueueMap(const sess::EnqueueMapRequest &req,
                                    sess::EnqueueMapResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.EnqueueMap(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}
