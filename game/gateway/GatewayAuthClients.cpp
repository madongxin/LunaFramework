/**
 * @file GatewayAuthClients.cpp
 * @brief Gateway 下游 Auth / Session / GameLogic 的 bRPC Channel 快照中心与兼容门面。
 *
 * 职责拆分：
 * - 本文件专注于 RCU 不可变 `RpcChannelSnapshot` 的构建、复用、原子发布与 fail-closed 查表；
 * - 具体 RPC 调用已按业务边界拆分为四个独立客户端：
 *   - `GatewayAuthClient`（AuthService 账号认证/注册）
 *   - `GatewaySessionClient`（SessionService 会话生命周期/重连/登出/顶号补偿）
 *   - `GatewaySceneClient`（场景/分线/副本调度与玩家跨服迁移路由）
 *   - `GatewayLogicClient`（GameLogic 定向绑定/快照迁移/业务 Dispatch）
 * - 本类保留原有 RPC 成员函数作为一行转发兼容层，确保 `HealthProbe`、单测及旧调用方零破坏。
 */
#include "GatewayAuthClients.h"

#include "BrpcNamingUtil.h"
#include "BrpcSslUtil.h"
#include "GatewayAuthClient.h"
#include "GatewayConfigPath.h"
#include "GatewayLogicClient.h"
#include "GatewaySceneClient.h"
#include "GatewaySessionClient.h"
#include "Logging.h"

#include <brpc/channel.h>

#include <atomic>
#include <memory>

GatewayAuthClients &GatewayAuthClients::Instance() {
    static GatewayAuthClients g;
    return g;
}

// 整份替换。旧快照还被读者拿着时不会拆掉里面的 Channel。
void GatewayAuthClients::Publish(std::shared_ptr<RpcChannelSnapshot> next) {
    if (!next)
        return;
    next->version = version_.fetch_add(1, std::memory_order_relaxed) + 1;
    std::atomic_store_explicit(&snap_, std::shared_ptr<const RpcChannelSnapshot>(std::move(next)),
                               std::memory_order_release);
}

// acquire 读到某一版完整快照。
std::shared_ptr<const RpcChannelSnapshot> GatewayAuthClients::CurrentSnapshot() const {
    return std::atomic_load_explicit(&snap_, std::memory_order_acquire);
}

bool GatewayAuthClients::ready() const {
    auto s = CurrentSnapshot();
    return s && s->session != nullptr;
}

size_t GatewayAuthClients::session_peer_count() const {
    auto s = CurrentSnapshot();
    return s ? s->session_peer_count : 0;
}

/** 解析地址串（支持 `list://` 直传或 CSV 拆分）后委托多节点重载初始化 Session Channel。 */
bool GatewayAuthClients::InitAuthSession(const std::string &session_addr_or_csv, int timeout_ms) {
    std::vector<std::string> addrs;
    if (session_addr_or_csv.rfind("list://", 0) == 0) {
        addrs.push_back(session_addr_or_csv);
    } else {
        GatewayConfigPath::SplitCsv(session_addr_or_csv, &addrs);
    }
    return InitAuthSession(addrs, timeout_ms);
}

/**
 * 构建新的 Session bRPC Channel（带可选 TLS 与多节点负载均衡）并原子发布快照。
 * - 空列表或 `ch->Init` 失败时直接返回并保留上一版快照，防止服务发现瞬时抖动清空可用连接；
 * - 新快照会完整继承上一版快照中的 `logic` Channel 映射，互不覆盖。
 */
bool GatewayAuthClients::InitAuthSession(const std::vector<std::string> &session_addrs,
                                         int timeout_ms) {
    if (session_addrs.empty()) {
        LOG_WARN << "GatewayAuthClients: ignore empty InitAuthSession (keep last snapshot)";
        return ready();
    }
    timeout_ms_.store(timeout_ms, std::memory_order_relaxed);
    const std::string naming = BuildListNamingUrl(session_addrs);
    auto ch = std::make_shared<brpc::Channel>();
    brpc::ChannelOptions opt;
    opt.timeout_ms = timeout_ms;
    opt.max_retry = 0;  // Acquire/Reconnect 等变更禁止框架层自动重试，由应用层按幂等语义控制
    BrpcSslUtil::SslFiles ssl;
    BrpcSslUtil::ApplyChannel(&opt, ssl);
    const std::string lb = SessionLoadBalancerName(session_addrs.size());
    const int rc =
        lb.empty() ? ch->Init(naming.c_str(), &opt) : ch->Init(naming.c_str(), lb.c_str(), &opt);
    if (rc != 0) {
        LOG_ERROR << "GatewayAuthClients session Init failed naming=" << naming
                  << " (keep last snapshot)";
        return false;
    }

    auto prev = CurrentSnapshot();
    auto next = std::make_shared<RpcChannelSnapshot>();
    next->session = std::move(ch);
    next->session_peer_count = session_addrs.size();
    if (prev) {
        // 保留既有 GameLogic Channel 视图，只替换 session 字段
        next->logic = prev->logic;
        next->logic_addrs = prev->logic_addrs;
        next->logic_ids = prev->logic_ids;
    }
    Publish(std::move(next));
    LOG_INFO << "GatewayAuthClients session ready naming=" << naming
             << " peers=" << session_addrs.size() << " lb=" << (lb.empty() ? "none" : lb);
    return true;
}

/**
 * 构建或增量复用各 GameLogic 节点的 bRPC Channel 并原子发布快照。
 * - 若某个 `logic_id` 对应的目标地址未变化，则直接复用上一版快照里的 `shared_ptr<brpc::Channel>`；
 * - 若地址变化，则新建 Channel；任意节点初始化失败时中止整批发布，保持上一版完整可用；
 * - 新快照继承上一版快照中的 `session` Channel。
 */
bool GatewayAuthClients::InitLogicChannels(const std::vector<std::string> &logic_addrs,
                                           const std::vector<std::string> &logic_ids,
                                           int timeout_ms) {
    if (logic_addrs.empty()) {
        LOG_WARN << "GatewayAuthClients: ignore empty InitLogicChannels (keep last snapshot)";
        auto s = CurrentSnapshot();
        return s && !s->logic.empty();
    }
    timeout_ms_.store(timeout_ms, std::memory_order_relaxed);
    std::unordered_map<std::string, std::shared_ptr<brpc::Channel>> built;
    std::vector<std::string> ids;
    ids.reserve(logic_addrs.size());
    auto prev = CurrentSnapshot();
    for (size_t i = 0; i < logic_addrs.size(); ++i) {
        const std::string id = i < logic_ids.size() && !logic_ids[i].empty()
                                   ? logic_ids[i]
                                   : ("gl-" + std::to_string(i));
        ids.push_back(id);
        if (prev) {
            auto it = prev->logic.find(id);
            // 快路径：索引位置、logic_id 与 addr 均未变化，直接复用旧 Channel
            if (it != prev->logic.end() && it->second && i < prev->logic_addrs.size() &&
                prev->logic_addrs[i] == logic_addrs[i] && i < prev->logic_ids.size() &&
                prev->logic_ids[i] == id) {
                built[id] = it->second;
                continue;
            }
            // 次路径：列表顺序改变但同 id 仍指向同一 addr 时复用；若 addr 改变则走下方重建
            if (it != prev->logic.end() && it->second) {
                for (size_t j = 0; j < prev->logic_ids.size(); ++j) {
                    if (prev->logic_ids[j] == id && j < prev->logic_addrs.size() &&
                        prev->logic_addrs[j] == logic_addrs[i]) {
                        built[id] = it->second;
                        break;
                    }
                }
                if (built.count(id))
                    continue;
            }
        }
        auto ch = std::make_shared<brpc::Channel>();
        brpc::ChannelOptions opt;
        opt.timeout_ms = timeout_ms;
        opt.max_retry = 0;
        if (ch->Init(logic_addrs[i].c_str(), &opt) != 0) {
            LOG_ERROR << "GatewayAuthClients logic Init failed " << logic_addrs[i]
                      << " (abort publish, keep last snapshot)";
            return false;
        }
        built[id] = std::move(ch);
    }
    if (built.empty()) {
        LOG_ERROR << "GatewayAuthClients logic built empty (keep last snapshot)";
        return false;
    }

    auto next = std::make_shared<RpcChannelSnapshot>();
    if (prev) {
        // 保留既有 Session Channel 视图，只替换 logic 集合
        next->session = prev->session;
        next->session_peer_count = prev->session_peer_count;
    }
    next->logic = std::move(built);
    next->logic_addrs = logic_addrs;
    next->logic_ids = std::move(ids);
    Publish(std::move(next));
    LOG_INFO << "GatewayAuthClients logic channels=" << CurrentSnapshot()->logic.size();
    return true;
}

/** 按 `logic_instance_id` 精确查找目标 GameLogic Channel（fail-closed，不做默认兜底）。 */
std::shared_ptr<brpc::Channel> GatewayAuthClients::SharedLogicChannel(const std::string &id) const {
    // fail-closed：未知 logic_server_id 绝不回退到首节点
    if (id.empty())
        return nullptr;
    auto s = CurrentSnapshot();
    if (!s)
        return nullptr;
    auto it = s->logic.find(id);
    if (it != s->logic.end())
        return it->second;
    LOG_ERROR << "GatewayAuthClients: unknown logic_server_id=" << id;
    return nullptr;
}

// ============================================================================
// 兼容转发门面：委托至按职责拆分后的四个专用客户端
// ============================================================================

bool GatewayAuthClients::AuthLogin(const auth::LoginRequest &req, auth::LoginResponse *rsp) {
    return GatewayAuthClient::Instance().Login(req, rsp);
}

bool GatewayAuthClients::AuthRegister(const auth::RegisterRequest &req,
                                      auth::RegisterResponse *rsp) {
    return GatewayAuthClient::Instance().Register(req, rsp);
}

bool GatewayAuthClients::AcquireSession(const sess::AcquireSessionRequest &req,
                                        sess::AcquireSessionResponse *rsp) {
    return GatewaySessionClient::Instance().AcquireSession(req, rsp);
}

bool GatewayAuthClients::ReconnectV2(const sess::ReconnectRequest &req,
                                     sess::ReconnectResponse *rsp) {
    return GatewaySessionClient::Instance().ReconnectV2(req, rsp);
}

bool GatewayAuthClients::PrepareReconnect(const sess::PrepareReconnectRequest &req,
                                          sess::PrepareReconnectResponse *rsp) {
    return GatewaySessionClient::Instance().PrepareReconnect(req, rsp);
}

bool GatewayAuthClients::CommitReconnect(const sess::CommitReconnectRequest &req,
                                         sess::CommitReconnectResponse *rsp) {
    return GatewaySessionClient::Instance().CommitReconnect(req, rsp);
}

bool GatewayAuthClients::AbortReconnect(const sess::AbortReconnectRequest &req,
                                        sess::AbortReconnectResponse *rsp) {
    return GatewaySessionClient::Instance().AbortReconnect(req, rsp);
}

bool GatewayAuthClients::MarkDisconnectedV2(const sess::MarkDisconnectedRequest &req,
                                            sess::MarkDisconnectedResponse *rsp) {
    return GatewaySessionClient::Instance().MarkDisconnectedV2(req, rsp);
}

bool GatewayAuthClients::GetSessionOperation(const sess::GetSessionOperationRequest &req,
                                             sess::GetSessionOperationResponse *rsp) {
    return GatewaySessionClient::Instance().GetSessionOperation(req, rsp);
}

bool GatewayAuthClients::LogoutV2(const sess::LogoutRequest &req, sess::LogoutResponse *rsp) {
    return GatewaySessionClient::Instance().LogoutV2(req, rsp);
}

bool GatewayAuthClients::RestorePreviousSession(const sess::RestorePreviousSessionRequest &req,
                                                sess::RestorePreviousSessionResponse *rsp) {
    return GatewaySessionClient::Instance().RestorePreviousSession(req, rsp);
}

bool GatewayAuthClients::NotifySessionReplaced(const sess::NotifySessionReplacedRequest &req,
                                               sess::NotifySessionReplacedResponse *rsp) {
    return GatewaySessionClient::Instance().NotifySessionReplaced(req, rsp);
}

bool GatewayAuthClients::BeginPlayerTransfer(const sess::BeginPlayerTransferRequest &req,
                                             sess::BeginPlayerTransferResponse *rsp) {
    return GatewaySceneClient::Instance().BeginPlayerTransfer(req, rsp);
}

bool GatewayAuthClients::CommitPlayerTransfer(const sess::CommitPlayerTransferRequest &req,
                                              sess::CommitPlayerTransferResponse *rsp) {
    return GatewaySceneClient::Instance().CommitPlayerTransfer(req, rsp);
}

bool GatewayAuthClients::AbortPlayerTransfer(const sess::AbortPlayerTransferRequest &req,
                                             sess::AbortPlayerTransferResponse *rsp) {
    return GatewaySceneClient::Instance().AbortPlayerTransfer(req, rsp);
}

bool GatewayAuthClients::GetPlayerRoute(const sess::GetPlayerRouteRequest &req,
                                        sess::GetPlayerRouteResponse *rsp) {
    return GatewaySceneClient::Instance().GetPlayerRoute(req, rsp);
}

bool GatewayAuthClients::UpdatePlayerRoute(const sess::UpdatePlayerRouteRequest &req,
                                           sess::UpdatePlayerRouteResponse *rsp) {
    return GatewaySceneClient::Instance().UpdatePlayerRoute(req, rsp);
}

bool GatewayAuthClients::ResolveOrCreateMap(const sess::ResolveOrCreateMapRequest &req,
                                            sess::ResolveOrCreateMapResponse *rsp) {
    return GatewaySceneClient::Instance().ResolveOrCreateMap(req, rsp);
}

bool GatewayAuthClients::QueryMapLines(const sess::QueryMapLinesRequest &req,
                                       sess::QueryMapLinesResponse *rsp) {
    return GatewaySceneClient::Instance().QueryMapLines(req, rsp);
}

bool GatewayAuthClients::CreateDungeon(const sess::CreateDungeonRequest &req,
                                       sess::CreateDungeonResponse *rsp) {
    return GatewaySceneClient::Instance().CreateDungeon(req, rsp);
}

bool GatewayAuthClients::SwitchLine(const sess::SwitchLineRequest &req,
                                    sess::SwitchLineResponse *rsp) {
    return GatewaySceneClient::Instance().SwitchLine(req, rsp);
}

bool GatewayAuthClients::EnqueueMap(const sess::EnqueueMapRequest &req,
                                    sess::EnqueueMapResponse *rsp) {
    return GatewaySceneClient::Instance().EnqueueMap(req, rsp);
}

bool GatewayAuthClients::BindPlayer(const std::string &logic_instance_id,
                                    const glrpc::BindPlayerRequest &req,
                                    glrpc::BindPlayerResponse *rsp) {
    return GatewayLogicClient::Instance().BindPlayer(logic_instance_id, req, rsp);
}

bool GatewayAuthClients::UnbindPlayer(const std::string &logic_instance_id,
                                      const glrpc::UnbindPlayerRequest &req,
                                      glrpc::UnbindPlayerResponse *rsp) {
    return GatewayLogicClient::Instance().UnbindPlayer(logic_instance_id, req, rsp);
}

void GatewayAuthClients::UnbindPlayerAsync(const std::string &logic_instance_id,
                                           const glrpc::UnbindPlayerRequest &req) {
    GatewayLogicClient::Instance().UnbindPlayerAsync(logic_instance_id, req);
}

bool GatewayAuthClients::FreezePlayer(const std::string &logic_instance_id,
                                      const glrpc::FreezePlayerRequest &req,
                                      glrpc::FreezePlayerResponse *rsp) {
    return GatewayLogicClient::Instance().FreezePlayer(logic_instance_id, req, rsp);
}

bool GatewayAuthClients::ExportPlayerSnapshot(const std::string &logic_instance_id,
                                              const glrpc::ExportPlayerSnapshotRequest &req,
                                              glrpc::ExportPlayerSnapshotResponse *rsp) {
    return GatewayLogicClient::Instance().ExportPlayerSnapshot(logic_instance_id, req, rsp);
}

bool GatewayAuthClients::ImportPlayerSnapshot(const std::string &logic_instance_id,
                                              const glrpc::ImportPlayerSnapshotRequest &req,
                                              glrpc::ImportPlayerSnapshotResponse *rsp) {
    return GatewayLogicClient::Instance().ImportPlayerSnapshot(logic_instance_id, req, rsp);
}

bool GatewayAuthClients::Dispatch(const std::string &logic_instance_id,
                                  const glrpc::ClientCommand &req, glrpc::CommandResult *rsp) {
    return GatewayLogicClient::Instance().Dispatch(logic_instance_id, req, rsp);
}
