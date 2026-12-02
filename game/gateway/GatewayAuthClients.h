#pragma once

/**
 * @file GatewayAuthClients.h
 * @brief Gateway 持有的 Auth/Session/GameLogic Channel 快照。
 *
 * Init 造一份新快照再整份替换。CurrentSnapshot 无锁读到某一版，RPC 期间不要假设下一读还是同一份。
 * 空地址或 Init 失败保留上一份，避免把已经可用的 Channel 清掉。
 */
#include "RpcChannelSnapshot.h"
#include "auth.pb.h"
#include "gamelogic_rpc.pb.h"
#include "session.pb.h"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace brpc {
class Channel;
}

/** Gateway 侧编排客户端：Auth / Session / GameLogic（不可变 Channel 快照）。 */
class GatewayAuthClients {
public:
    static GatewayAuthClients &Instance();

    bool InitAuthSession(const std::string &session_addr_or_csv, int timeout_ms = 3000);
    bool InitAuthSession(const std::vector<std::string> &session_addrs, int timeout_ms = 3000);
    size_t session_peer_count() const;
    bool InitLogicChannels(const std::vector<std::string> &logic_addrs,
                           const std::vector<std::string> &logic_ids, int timeout_ms = 3000);
    bool ready() const;

    std::shared_ptr<const RpcChannelSnapshot> CurrentSnapshot() const;

    bool AuthLogin(const auth::LoginRequest &req, auth::LoginResponse *rsp);
    bool AuthRegister(const auth::RegisterRequest &req, auth::RegisterResponse *rsp);
    bool AcquireSession(const sess::AcquireSessionRequest &req, sess::AcquireSessionResponse *rsp);
    bool ReconnectV2(const sess::ReconnectRequest &req, sess::ReconnectResponse *rsp);
    bool PrepareReconnect(const sess::PrepareReconnectRequest &req,
                          sess::PrepareReconnectResponse *rsp);
    bool CommitReconnect(const sess::CommitReconnectRequest &req,
                         sess::CommitReconnectResponse *rsp);
    bool AbortReconnect(const sess::AbortReconnectRequest &req, sess::AbortReconnectResponse *rsp);
    bool MarkDisconnectedV2(const sess::MarkDisconnectedRequest &req,
                            sess::MarkDisconnectedResponse *rsp);
    bool GetSessionOperation(const sess::GetSessionOperationRequest &req,
                             sess::GetSessionOperationResponse *rsp);
    bool LogoutV2(const sess::LogoutRequest &req, sess::LogoutResponse *rsp);
    bool RestorePreviousSession(const sess::RestorePreviousSessionRequest &req,
                                sess::RestorePreviousSessionResponse *rsp);
    bool NotifySessionReplaced(const sess::NotifySessionReplacedRequest &req,
                               sess::NotifySessionReplacedResponse *rsp);
    bool BeginPlayerTransfer(const sess::BeginPlayerTransferRequest &req,
                             sess::BeginPlayerTransferResponse *rsp);
    bool CommitPlayerTransfer(const sess::CommitPlayerTransferRequest &req,
                              sess::CommitPlayerTransferResponse *rsp);
    bool AbortPlayerTransfer(const sess::AbortPlayerTransferRequest &req,
                             sess::AbortPlayerTransferResponse *rsp);
    bool GetPlayerRoute(const sess::GetPlayerRouteRequest &req, sess::GetPlayerRouteResponse *rsp);
    bool UpdatePlayerRoute(const sess::UpdatePlayerRouteRequest &req,
                           sess::UpdatePlayerRouteResponse *rsp);
    bool ResolveOrCreateMap(const sess::ResolveOrCreateMapRequest &req,
                            sess::ResolveOrCreateMapResponse *rsp);
    bool QueryMapLines(const sess::QueryMapLinesRequest &req, sess::QueryMapLinesResponse *rsp);
    bool CreateDungeon(const sess::CreateDungeonRequest &req, sess::CreateDungeonResponse *rsp);
    bool SwitchLine(const sess::SwitchLineRequest &req, sess::SwitchLineResponse *rsp);
    bool EnqueueMap(const sess::EnqueueMapRequest &req, sess::EnqueueMapResponse *rsp);
    bool BindPlayer(const std::string &logic_instance_id, const glrpc::BindPlayerRequest &req,
                    glrpc::BindPlayerResponse *rsp);
    bool UnbindPlayer(const std::string &logic_instance_id, const glrpc::UnbindPlayerRequest &req,
                      glrpc::UnbindPlayerResponse *rsp);
    /** 异步 UnbindPlayer：不阻塞调用线程；失败仅记日志 */
    void UnbindPlayerAsync(const std::string &logic_instance_id,
                           const glrpc::UnbindPlayerRequest &req);
    bool FreezePlayer(const std::string &logic_instance_id, const glrpc::FreezePlayerRequest &req,
                      glrpc::FreezePlayerResponse *rsp);
    bool ExportPlayerSnapshot(const std::string &logic_instance_id,
                              const glrpc::ExportPlayerSnapshotRequest &req,
                              glrpc::ExportPlayerSnapshotResponse *rsp);
    bool ImportPlayerSnapshot(const std::string &logic_instance_id,
                              const glrpc::ImportPlayerSnapshotRequest &req,
                              glrpc::ImportPlayerSnapshotResponse *rsp);
    bool Dispatch(const std::string &logic_instance_id, const glrpc::ClientCommand &req,
                  glrpc::CommandResult *rsp);

private:
    GatewayAuthClients() = default;
    std::shared_ptr<brpc::Channel> SharedLogicChannel(const std::string &id);
    void Publish(std::shared_ptr<RpcChannelSnapshot> next);

    std::shared_ptr<const RpcChannelSnapshot> snap_{std::make_shared<RpcChannelSnapshot>()};
    std::atomic<uint64_t> version_{0};
    int timeout_ms_ = 3000;
};
