#pragma once

/**
 * @file GatewayLogicClient.h
 * @brief Gateway 侧定向 GameLogicService RPC 客户端（按 logic_instance_id 精确路由，fail-closed）。
 *
 * 仅覆盖 GameLogic 绑定、解绑、跨服迁移快照（Freeze / Export / Import）与正式业务指令 Dispatch，
 * 与账号鉴权及会话管理彻底解耦（GameLogic 永不接触账号密码）。
 */
#include "gamelogic_rpc.pb.h"

#include <string>

/** Gateway -> GameLogicService 定向客户端单例。 */
class GatewayLogicClient {
public:
    static GatewayLogicClient &Instance();

    /**
     * 将玩家绑定到指定 GameLogic 实例。
     * 传输层失败时内置最多 4 次退避重试（间隔 250ms）；业务拒绝则立即返回 false。
     */
    bool BindPlayer(const std::string &logic_instance_id, const glrpc::BindPlayerRequest &req,
                    glrpc::BindPlayerResponse *rsp);

    /** 同步解绑指定 GameLogic 上的玩家（清理在线态与 AOI）。 */
    bool UnbindPlayer(const std::string &logic_instance_id, const glrpc::UnbindPlayerRequest &req,
                      glrpc::UnbindPlayerResponse *rsp);

    /** 异步 UnbindPlayer（fire-and-forget）：不阻塞调用线程，失败仅记日志。 */
    void UnbindPlayerAsync(const std::string &logic_instance_id,
                           const glrpc::UnbindPlayerRequest &req);

    /** 跨服迁移前冻结源 GameLogic 上的玩家状态（同时校验 RPC 与 `rsp->ok()`）。 */
    bool FreezePlayer(const std::string &logic_instance_id, const glrpc::FreezePlayerRequest &req,
                      glrpc::FreezePlayerResponse *rsp);

    /** 从源 GameLogic 导出玩家运行时快照（同时校验 RPC 与 `rsp->ok()`）。 */
    bool ExportPlayerSnapshot(const std::string &logic_instance_id,
                              const glrpc::ExportPlayerSnapshotRequest &req,
                              glrpc::ExportPlayerSnapshotResponse *rsp);

    /** 向目标 GameLogic 导入玩家快照（同时校验 RPC 与 `rsp->ok()`）。 */
    bool ImportPlayerSnapshot(const std::string &logic_instance_id,
                              const glrpc::ImportPlayerSnapshotRequest &req,
                              glrpc::ImportPlayerSnapshotResponse *rsp);

    /** 向指定 GameLogic 转发已鉴权玩家的正式业务命令（ClientCommand -> CommandResult）。 */
    bool Dispatch(const std::string &logic_instance_id, const glrpc::ClientCommand &req,
                  glrpc::CommandResult *rsp);

private:
    GatewayLogicClient() = default;
};
