/**
 * Loop 退出或启动失败后的停服收尾。不负责 EventLoop::Loop（由 RunServer 显式驱动）。
 */
#include "bootstrap/GracefulShutdown.h"
#include "bootstrap/Role.h"

#include "bootstrap/BootstrapEnvConfig.h"
#include "bootstrap/GameTcpStart.h"
#include "bootstrap/LocalRegistry.h"

#include "Logging.h"
#include "NodeDrainController.h"
#include "ServiceHealth.h"

#include <chrono>
#include <cstdlib>
#include <thread>

#include "FriendService.h"
#include "GameLogic.h"
#include "GameTcpGateway.h"
#include "RpcWorkerPool.h"
#include "GameDbBrpcServer.h"
#include "GameLogicBrpcServer.h"
#include "GatewayPushServer.h"
#include "GlobalServiceBrpcServer.h"
#include "SessionBrpcServer.h"

void BootstrapGracefulShutdown(const std::string &role,
                               std::unique_ptr<GameTcpGateway> &game_tcp_gw,
                               int drain_sec_override) {
    // 先宣告 draining：/ready 变坏，拒绝新登录/进图（配合 LoginAdmission 等）
    ServiceHealth::Instance().SetDraining(true);
    ServiceHealth::Instance().SetReady(false);
    LOG_INFO << "graceful shutdown begin role=" << role;
    if (RoleIn(role, {Role::GlobalService, Role::All, Role::Gamelogic}))
        FriendService::Instance().StopPresenceFanout();
    if (game_tcp_gw)
        game_tcp_gw->StopAccepting();  // 停 listen，已有连接仍可收尾
    LocalRegistry::MarkDraining();
    {
        // 给负载均衡 / 上游一点时间感知 not-ready；启动失败可 override=0 跳过
        int drain_sec = 2;
        if (drain_sec_override >= 0) {
            drain_sec = drain_sec_override > 60 ? 60 : drain_sec_override;
        } else {
            DrainSecFromEnv(&drain_sec);
        }
        if (drain_sec > 0) {
            LOG_INFO << "drain wait_sec=" << drain_sec << " (reject new login/enter_map)";
            NodeDrainController::Instance().BeginDrain("graceful_shutdown", drain_sec);
            NodeDrainController::Instance().WaitUntilDrained(100);
        }
    }
    LocalRegistry::UnregisterAll();
    if (RoleIn(role, {Role::Gamelogic, Role::All})) {
        GameLogic::Instance().FlushAllLastSafe("graceful_shutdown");
        GameLogic::Instance().StopAoiPublisher();
        RpcWorkerPool::Instance().Stop();
    }
    // 按角色停对应 brpc；role=all 全停
    if (RoleIn(role, {Role::Session, Role::All}))
        SessionBrpcServer::Instance().Stop();
    if (RoleIn(role, {Role::Gamelogic, Role::All}))
        GameLogicBrpcServer::Instance().Stop();
    if (RoleIn(role, {Role::GlobalService, Role::All}))
        GlobalServiceBrpcServer::Instance().Stop();
    if (RoleIn(role, {Role::GameDb, Role::All}))
        GameDbBrpcServer::Instance().Stop();
    if (RoleIn(role, {Role::Gateway, Role::All}))
        GatewayPushServer::Instance().Stop();
    // Game TCP 析构会 join 线程；gateway 侧 RpcWorkerPool 在 Run 末尾停
    BootstrapStopGameTcp(game_tcp_gw);
    LOG_INFO << "graceful shutdown done role=" << role;
}
