/**
 * @file GatewayAuthClients.cpp
 * @brief Gateway 下游 Auth / Session / GameLogic 的 bRPC Channel 快照与 RPC 封装实现。
 *
 * 核心设计：
 * 1. RCU 风格不可变快照：Init 构造新 `RpcChannelSnapshot` 后原子 release 发布，读者无锁 acquire 读取；
 *    即使发生热更新，旧快照上的在途 RPC 仍持有 `shared_ptr` 不会悬空。
 * 2. 防隐式重放：所有 bRPC Channel 统一设置 `max_retry = 0`，避免框架层自动重试导致状态变更重复执行；
 *    多 peer 的幂等/可重试接口（如 Login/Register/AcquireSession/Reconnect）由应用层显式按 `session_peer_count` 轮询重试。
 * 3. Fail-Closed 路由：`SharedLogicChannel` 严格按 `logic_instance_id` 精确匹配，未知 ID 直接返回空指针。
 */
#include "GatewayAuthClients.h"

#include "BrpcNamingUtil.h"
#include "BrpcSslUtil.h"
#include "GatewayConfigPath.h"
#include "Logging.h"

#include <brpc/channel.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <unistd.h>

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
 * - 空列表或 `ch->Init` 失败时直接返回并保留上一版快照，防止服务发现瞬时抖动清空可用连接。
 * - 新快照会完整继承上一版快照中的 `logic` Channel 映射，互不覆盖。
 */
bool GatewayAuthClients::InitAuthSession(const std::vector<std::string> &session_addrs,
                                         int timeout_ms) {
    if (session_addrs.empty()) {
        LOG_WARN << "GatewayAuthClients: ignore empty InitAuthSession (keep last snapshot)";
        return ready();
    }
    timeout_ms_ = timeout_ms;
    const std::string naming = BuildListNamingUrl(session_addrs);
    auto ch = std::make_shared<brpc::Channel>();
    brpc::ChannelOptions opt;
    opt.timeout_ms = timeout_ms_;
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
    timeout_ms_ = timeout_ms;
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
        opt.timeout_ms = timeout_ms_;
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
std::shared_ptr<brpc::Channel> GatewayAuthClients::SharedLogicChannel(const std::string &id) {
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
// AuthService RPC（支持多 Session peer 故障切换重试）
// ============================================================================

/** 调用 AuthService.Login；多节点时在传输失败后按 peer 数量切节点重试。 */
bool GatewayAuthClients::AuthLogin(const auth::LoginRequest &req, auth::LoginResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    const size_t tries = std::max<size_t>(1, s->session_peer_count);
    for (size_t i = 0; i < tries; ++i) {
        auth::AuthService_Stub stub(s->session.get());
        brpc::Controller cntl;
        cntl.set_timeout_ms(timeout_ms_);
        stub.Login(&cntl, &req, rsp, nullptr);
        if (!cntl.Failed())
            return true;
        if (i + 1 < tries)
            LOG_WARN << "GatewayAuthClients AuthLogin retry peer_fail=" << cntl.ErrorText();
    }
    return false;
}

/** 调用 AuthService.Register；多节点时按 peer 数量应用层重试。 */
bool GatewayAuthClients::AuthRegister(const auth::RegisterRequest &req,
                                      auth::RegisterResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    const size_t tries = std::max<size_t>(1, s->session_peer_count);
    for (size_t i = 0; i < tries; ++i) {
        auth::AuthService_Stub stub(s->session.get());
        brpc::Controller cntl;
        cntl.set_timeout_ms(timeout_ms_);
        stub.Register(&cntl, &req, rsp, nullptr);
        if (!cntl.Failed())
            return true;
        if (i + 1 < tries)
            LOG_WARN << "GatewayAuthClients AuthRegister retry peer_fail=" << cntl.ErrorText();
    }
    return false;
}

// ============================================================================
// SessionService 生命周期 RPC（前四项带 operation_id 幂等，支持多 peer 重试）
// ============================================================================

/** 调用 SessionService.AcquireSession；依赖请求内 `operation_id` 实现多 peer 安全重试。 */
bool GatewayAuthClients::AcquireSession(const sess::AcquireSessionRequest &req,
                                        sess::AcquireSessionResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    // 变更类：框架 max_retry=0；多 peer 时应用层按 peer 数重试（依赖 operation_id 幂等）
    const size_t tries = std::max<size_t>(1, s->session_peer_count);
    for (size_t i = 0; i < tries; ++i) {
        sess::SessionService_Stub stub(s->session.get());
        brpc::Controller cntl;
        cntl.set_timeout_ms(timeout_ms_);
        stub.AcquireSession(&cntl, &req, rsp, nullptr);
        if (!cntl.Failed())
            return true;
        if (i + 1 < tries)
            LOG_WARN << "GatewayAuthClients AcquireSession retry peer_fail=" << cntl.ErrorText();
    }
    return false;
}

/** 调用 SessionService.ReconnectV2（支持多 peer 幂等重试）。 */
bool GatewayAuthClients::ReconnectV2(const sess::ReconnectRequest &req,
                                     sess::ReconnectResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    const size_t tries = std::max<size_t>(1, s->session_peer_count);
    for (size_t i = 0; i < tries; ++i) {
        sess::SessionService_Stub stub(s->session.get());
        brpc::Controller cntl;
        cntl.set_timeout_ms(timeout_ms_);
        stub.ReconnectV2(&cntl, &req, rsp, nullptr);
        if (!cntl.Failed())
            return true;
        if (i + 1 < tries)
            LOG_WARN << "GatewayAuthClients ReconnectV2 retry peer_fail=" << cntl.ErrorText();
    }
    return false;
}

/** 调用 SessionService.PrepareReconnect（两阶段重连预占，支持多 peer 重试）。 */
bool GatewayAuthClients::PrepareReconnect(const sess::PrepareReconnectRequest &req,
                                          sess::PrepareReconnectResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    const size_t tries = std::max<size_t>(1, s->session_peer_count);
    for (size_t i = 0; i < tries; ++i) {
        sess::SessionService_Stub stub(s->session.get());
        brpc::Controller cntl;
        cntl.set_timeout_ms(timeout_ms_);
        stub.PrepareReconnect(&cntl, &req, rsp, nullptr);
        if (!cntl.Failed())
            return true;
        if (i + 1 < tries)
            LOG_WARN << "GatewayAuthClients PrepareReconnect retry peer_fail=" << cntl.ErrorText();
    }
    return false;
}

/** 调用 SessionService.CommitReconnect（两阶段重连提交，支持多 peer 重试）。 */
bool GatewayAuthClients::CommitReconnect(const sess::CommitReconnectRequest &req,
                                         sess::CommitReconnectResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    const size_t tries = std::max<size_t>(1, s->session_peer_count);
    for (size_t i = 0; i < tries; ++i) {
        sess::SessionService_Stub stub(s->session.get());
        brpc::Controller cntl;
        cntl.set_timeout_ms(timeout_ms_);
        stub.CommitReconnect(&cntl, &req, rsp, nullptr);
        if (!cntl.Failed())
            return true;
        if (i + 1 < tries)
            LOG_WARN << "GatewayAuthClients CommitReconnect retry peer_fail=" << cntl.ErrorText();
    }
    return false;
}

// ---- 以下为单次 RPC（无应用层循环重试，返回值仅反映传输层是否成功，除非显式检查 rsp->ok()） ----

/** 回滚未提交的两阶段重连。 */
bool GatewayAuthClients::AbortReconnect(const sess::AbortReconnectRequest &req,
                                        sess::AbortReconnectResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.AbortReconnect(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 标记会话断线进入宽限期（不等于登出）。 */
bool GatewayAuthClients::MarkDisconnectedV2(const sess::MarkDisconnectedRequest &req,
                                            sess::MarkDisconnectedResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.MarkDisconnectedV2(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 查询幂等操作记录（常用于 AcquireSession/Reconnect 超时后的结果确认）。 */
bool GatewayAuthClients::GetSessionOperation(const sess::GetSessionOperationRequest &req,
                                             sess::GetSessionOperationResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.GetSessionOperation(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 执行权威登出。 */
bool GatewayAuthClients::LogoutV2(const sess::LogoutRequest &req, sess::LogoutResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.LogoutV2(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 顶号场景下 BindPlayer 失败后的补偿：恢复被替换的前序会话。 */
bool GatewayAuthClients::RestorePreviousSession(const sess::RestorePreviousSessionRequest &req,
                                                sess::RestorePreviousSessionResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.RestorePreviousSession(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 通知 Session 服务旧会话已被新连接顶替。 */
bool GatewayAuthClients::NotifySessionReplaced(const sess::NotifySessionReplacedRequest &req,
                                               sess::NotifySessionReplacedResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.NotifySessionReplaced(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

// ============================================================================
// SessionService 跨服迁移、路由与场景调度 RPC
// ============================================================================

/** 开启玩家跨 Logic 迁移。 */
bool GatewayAuthClients::BeginPlayerTransfer(const sess::BeginPlayerTransferRequest &req,
                                             sess::BeginPlayerTransferResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.BeginPlayerTransfer(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 提交玩家跨 Logic 迁移。 */
bool GatewayAuthClients::CommitPlayerTransfer(const sess::CommitPlayerTransferRequest &req,
                                              sess::CommitPlayerTransferResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.CommitPlayerTransfer(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 中止玩家跨 Logic 迁移。 */
bool GatewayAuthClients::AbortPlayerTransfer(const sess::AbortPlayerTransferRequest &req,
                                             sess::AbortPlayerTransferResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.AbortPlayerTransfer(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 查询玩家当前权威路由（所在 GameLogic 与场景实例）。 */
bool GatewayAuthClients::GetPlayerRoute(const sess::GetPlayerRouteRequest &req,
                                        sess::GetPlayerRouteResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.GetPlayerRoute(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 更新玩家权威路由；同时校验传输成功与业务 `rsp->ok()`。 */
bool GatewayAuthClients::UpdatePlayerRoute(const sess::UpdatePlayerRouteRequest &req,
                                           sess::UpdatePlayerRouteResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.UpdatePlayerRoute(&cntl, &req, rsp, nullptr);
    return !cntl.Failed() && rsp->ok();
}

/** 解析或按需创建目标场景实例（LINE / DUNGEON）。 */
bool GatewayAuthClients::ResolveOrCreateMap(const sess::ResolveOrCreateMapRequest &req,
                                            sess::ResolveOrCreateMapResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.ResolveOrCreateMap(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 查询指定地图下的可用分线列表。 */
bool GatewayAuthClients::QueryMapLines(const sess::QueryMapLinesRequest &req,
                                       sess::QueryMapLinesResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.QueryMapLines(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 创建副本实例。 */
bool GatewayAuthClients::CreateDungeon(const sess::CreateDungeonRequest &req,
                                       sess::CreateDungeonResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.CreateDungeon(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 请求切换分线。 */
bool GatewayAuthClients::SwitchLine(const sess::SwitchLineRequest &req,
                                    sess::SwitchLineResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.SwitchLine(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 目标场景满员时加入排队队列。 */
bool GatewayAuthClients::EnqueueMap(const sess::EnqueueMapRequest &req,
                                    sess::EnqueueMapResponse *rsp) {
    auto s = CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.EnqueueMap(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

// ============================================================================
// GameLogicService 定向 RPC（按 logic_instance_id 精确路由）
// ============================================================================

/**
 * 同步绑定玩家到指定 GameLogic 实例。
 * - 若 RPC 正常返回但 `rsp->ok()` 为 false（业务拒绝，如 fence 过期），立即返回 false 不重试；
 * - 若 RPC 传输失败（如节点短时抖动/建连中），最多尝试 4 次，每次退避 250ms。
 */
bool GatewayAuthClients::BindPlayer(const std::string &logic_instance_id,
                                    const glrpc::BindPlayerRequest &req,
                                    glrpc::BindPlayerResponse *rsp) {
    auto ch = SharedLogicChannel(logic_instance_id);
    if (!ch || !rsp)
        return false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        glrpc::GameLogicService_Stub stub(ch.get());
        brpc::Controller cntl;
        cntl.set_timeout_ms(timeout_ms_);
        rsp->Clear();
        stub.BindPlayer(&cntl, &req, rsp, nullptr);
        if (!cntl.Failed() && rsp->ok())
            return true;
        if (!cntl.Failed())
            return false;  // 业务层明确拒绝，无需重试
        LOG_WARN << "BindPlayer rpc failed logic=" << logic_instance_id << " attempt=" << attempt
                 << " err=" << cntl.ErrorText();
        if (attempt == 3)
            break;
        ::usleep(250000);
    }
    return false;
}

/** 同步解绑目标 GameLogic 上的玩家。 */
bool GatewayAuthClients::UnbindPlayer(const std::string &logic_instance_id,
                                      const glrpc::UnbindPlayerRequest &req,
                                      glrpc::UnbindPlayerResponse *rsp) {
    auto ch = SharedLogicChannel(logic_instance_id);
    if (!ch || !rsp)
        return false;
    glrpc::GameLogicService_Stub stub(ch.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.UnbindPlayer(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/**
 * 异步解绑目标 GameLogic 上的玩家（fire-and-forget，不阻塞调用方）。
 * - 堆上分配 `UnbindCtx` 并持有一份 `channel_keep`，确保即使快照热更新旧 Channel 也能活到回调结束；
 * - 回调内使用 `unique_ptr` 接管释放 `UnbindCtx`，失败仅记录告警日志。
 */
void GatewayAuthClients::UnbindPlayerAsync(const std::string &logic_instance_id,
                                           const glrpc::UnbindPlayerRequest &req) {
    auto ch = SharedLogicChannel(logic_instance_id);
    if (!ch)
        return;
    struct UnbindCtx {
        brpc::Controller cntl;
        glrpc::UnbindPlayerRequest req;
        glrpc::UnbindPlayerResponse rsp;
        std::shared_ptr<brpc::Channel> channel_keep;
        std::string logic_id;
        uint64_t player_id = 0;
    };
    // bRPC 在回调结束时 delete 这个 ctx，不能交给 unique_ptr。
    auto *ctx = new UnbindCtx();
    ctx->channel_keep = ch;
    ctx->logic_id = logic_instance_id;
    ctx->player_id = req.player_id();
    ctx->req = req;
    ctx->cntl.set_timeout_ms(timeout_ms_);
    glrpc::GameLogicService_Stub stub(ch.get());
    stub.UnbindPlayer(&ctx->cntl, &ctx->req, &ctx->rsp,
                      brpc::NewCallback(
                          +[](UnbindCtx *c) {
                              std::unique_ptr<UnbindCtx> guard(c);
                              if (c->cntl.Failed() || !c->rsp.ok()) {
                                  LOG_WARN << "UnbindPlayerAsync failed player=" << c->player_id
                                           << " logic=" << c->logic_id << " err="
                                           << (c->cntl.Failed() ? c->cntl.ErrorText()
                                                                : c->rsp.message());
                              }
                          },
                          ctx));
}

/** 冻结源 GameLogic 上的玩家（跨服迁移前暂停其状态变更；同时校验 `rsp->ok()`）。 */
bool GatewayAuthClients::FreezePlayer(const std::string &logic_instance_id,
                                      const glrpc::FreezePlayerRequest &req,
                                      glrpc::FreezePlayerResponse *rsp) {
    auto ch = SharedLogicChannel(logic_instance_id);
    if (!ch || !rsp)
        return false;
    glrpc::GameLogicService_Stub stub(ch.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.FreezePlayer(&cntl, &req, rsp, nullptr);
    return !cntl.Failed() && rsp->ok();
}

/** 从源 GameLogic 导出玩家运行时快照（同时校验 `rsp->ok()`）。 */
bool GatewayAuthClients::ExportPlayerSnapshot(const std::string &logic_instance_id,
                                              const glrpc::ExportPlayerSnapshotRequest &req,
                                              glrpc::ExportPlayerSnapshotResponse *rsp) {
    auto ch = SharedLogicChannel(logic_instance_id);
    if (!ch || !rsp)
        return false;
    glrpc::GameLogicService_Stub stub(ch.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.ExportPlayerSnapshot(&cntl, &req, rsp, nullptr);
    return !cntl.Failed() && rsp->ok();
}

/** 向目标 GameLogic 导入玩家运行时快照（同时校验 `rsp->ok()`）。 */
bool GatewayAuthClients::ImportPlayerSnapshot(const std::string &logic_instance_id,
                                              const glrpc::ImportPlayerSnapshotRequest &req,
                                              glrpc::ImportPlayerSnapshotResponse *rsp) {
    auto ch = SharedLogicChannel(logic_instance_id);
    if (!ch || !rsp)
        return false;
    glrpc::GameLogicService_Stub stub(ch.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.ImportPlayerSnapshot(&cntl, &req, rsp, nullptr);
    return !cntl.Failed() && rsp->ok();
}

/** 向指定 GameLogic 分发已鉴权玩家的正式业务指令。 */
bool GatewayAuthClients::Dispatch(const std::string &logic_instance_id,
                                  const glrpc::ClientCommand &req, glrpc::CommandResult *rsp) {
    auto ch = SharedLogicChannel(logic_instance_id);
    if (!ch || !rsp)
        return false;
    glrpc::GameLogicService_Stub stub(ch.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms_);
    stub.Dispatch(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}
