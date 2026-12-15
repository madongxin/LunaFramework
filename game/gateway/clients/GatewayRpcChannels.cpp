/**
 * @file GatewayRpcChannels.cpp
 * @brief Gateway 下游 Auth / Session / GameLogic 的 bRPC Channel 不可变快照中心实现。
 */
#include "GatewayRpcChannels.h"

#include "BrpcNamingUtil.h"
#include "BrpcSslUtil.h"
#include "GatewayConfigPath.h"
#include "Logging.h"

#include <brpc/channel.h>

#include <atomic>
#include <memory>

GatewayRpcChannels &GatewayRpcChannels::Instance() {
    static GatewayRpcChannels g;
    return g;
}

// 整份替换。旧快照还被读者拿着时不会拆掉里面的 Channel。
void GatewayRpcChannels::Publish(std::shared_ptr<RpcChannelSnapshot> next) {
    if (!next)
        return;
    next->version = version_.fetch_add(1, std::memory_order_relaxed) + 1;
    std::atomic_store_explicit(&snap_, std::shared_ptr<const RpcChannelSnapshot>(std::move(next)),
                               std::memory_order_release);
}

// acquire 读到某一版完整快照。
std::shared_ptr<const RpcChannelSnapshot> GatewayRpcChannels::CurrentSnapshot() const {
    return std::atomic_load_explicit(&snap_, std::memory_order_acquire);
}

bool GatewayRpcChannels::ready() const {
    auto s = CurrentSnapshot();
    return s && s->session != nullptr;
}

size_t GatewayRpcChannels::session_peer_count() const {
    auto s = CurrentSnapshot();
    return s ? s->session_peer_count : 0;
}

/** 解析地址串（支持 `list://` 直传或 CSV 拆分）后委托多节点重载初始化 Session Channel。 */
bool GatewayRpcChannels::InitAuthSession(const std::string &session_addr_or_csv, int timeout_ms) {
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
bool GatewayRpcChannels::InitAuthSession(const std::vector<std::string> &session_addrs,
                                         int timeout_ms) {
    if (session_addrs.empty()) {
        LOG_WARN << "GatewayRpcChannels: ignore empty InitAuthSession (keep last snapshot)";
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
        LOG_ERROR << "GatewayRpcChannels session Init failed naming=" << naming
                  << " (keep last snapshot)";
        return false;
    }

    auto prev = CurrentSnapshot();
    auto next = std::make_shared<RpcChannelSnapshot>();
    next->session = std::move(ch);
    next->session_peer_count = session_addrs.size();
    if (prev) {
        next->logic = prev->logic;
        next->logic_addrs = prev->logic_addrs;
        next->logic_ids = prev->logic_ids;
    }
    Publish(std::move(next));
    LOG_INFO << "GatewayRpcChannels session ready naming=" << naming
             << " peers=" << session_addrs.size() << " lb=" << (lb.empty() ? "none" : lb);
    return true;
}

/**
 * 构建或增量复用各 GameLogic 节点的 bRPC Channel 并原子发布快照。
 * - 若某个 `logic_id` 对应的目标地址未变化，则直接复用上一版快照里的 `shared_ptr<brpc::Channel>`；
 * - 若地址变化，则新建 Channel；任意节点初始化失败时中止整批发布，保持上一版完整可用；
 * - 新快照继承上一版快照中的 `session` Channel。
 */
bool GatewayRpcChannels::InitLogicChannels(const std::vector<std::string> &logic_addrs,
                                           const std::vector<std::string> &logic_ids,
                                           int timeout_ms) {
    if (logic_addrs.empty()) {
        LOG_WARN << "GatewayRpcChannels: ignore empty InitLogicChannels (keep last snapshot)";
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
            if (it != prev->logic.end() && it->second && i < prev->logic_addrs.size() &&
                prev->logic_addrs[i] == logic_addrs[i] && i < prev->logic_ids.size() &&
                prev->logic_ids[i] == id) {
                built[id] = it->second;
                continue;
            }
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
            LOG_ERROR << "GatewayRpcChannels logic Init failed " << logic_addrs[i]
                      << " (abort publish, keep last snapshot)";
            return false;
        }
        built[id] = std::move(ch);
    }
    if (built.empty()) {
        LOG_ERROR << "GatewayRpcChannels logic built empty (keep last snapshot)";
        return false;
    }

    auto next = std::make_shared<RpcChannelSnapshot>();
    if (prev) {
        next->session = prev->session;
        next->session_peer_count = prev->session_peer_count;
    }
    next->logic = std::move(built);
    next->logic_addrs = logic_addrs;
    next->logic_ids = std::move(ids);
    Publish(std::move(next));
    LOG_INFO << "GatewayRpcChannels logic channels=" << CurrentSnapshot()->logic.size();
    return true;
}

/** 按 `logic_instance_id` 精确查找目标 GameLogic Channel（fail-closed，不做默认兜底）。 */
std::shared_ptr<brpc::Channel> GatewayRpcChannels::SharedLogicChannel(const std::string &id) const {
    if (id.empty())
        return nullptr;
    auto s = CurrentSnapshot();
    if (!s)
        return nullptr;
    auto it = s->logic.find(id);
    if (it != s->logic.end())
        return it->second;
    LOG_ERROR << "GatewayRpcChannels: unknown logic_server_id=" << id;
    return nullptr;
}
