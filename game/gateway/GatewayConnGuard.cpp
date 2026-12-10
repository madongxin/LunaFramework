/**
 * @file GatewayConnGuard.cpp
 * @brief GatewayConnGuard 实现：连接状态表、IP 建连桶与各 Check* 滑动窗口
 *
 * 状态存于匿名命名空间的 g_conns/g_ips；所有公开方法经 g_mu 保护。
 * 限流阈值常量与 OpsMetrics 计数在各 Check* 路径更新。
 */

#include "GatewayConnGuard.h"
#include "TimeNow.h"

#include "OpsMetrics.h"
#include "ProtocolHandshake.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>
#include "NetIoEnvConfig.h"

namespace {

/** 单调时钟毫秒时间戳（不受系统墙钟回拨影响，用于限流窗口与空闲超时计算）。 */
int64_t NowMs() { return SteadyNowMs(); }

/** 从已接入 socket fd 提取 IPv4 对端地址；失败时返回 `"unknown"`。 */
std::string IpFromFd(int fd) {
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    if (::getpeername(fd, reinterpret_cast<sockaddr *>(&addr), &len) != 0)
        return "unknown";
    char buf[INET_ADDRSTRLEN] = {0};
    if (!::inet_ntop(AF_INET, &addr.sin_addr, buf, sizeof(buf)))
        return "unknown";
    return buf;
}

/** 单条 TCP 连接的内存级限流、握手与空闲计时状态（纯内存，不触碰 Redis/MySQL）。 */
struct ConnState {
    bool hello_ok = false;          // 是否已通过 ClientHello 协议握手
    int64_t connected_ms = 0;       // 连接建立时刻（ms）
    int64_t last_rx_ms = 0;         // 最近一次收到有效帧/心跳的时刻（ms）
    int64_t last_hb_ms = 0;         // 最近一次合法心跳时刻（ms）
    int64_t frame_window_ms = 0;    // 帧速率 1s 窗口起始时刻
    uint32_t frames_in_window = 0;  // 当前 1s 窗口内已收帧数
    uint32_t bytes_in_window = 0;   // 当前 1s 窗口内已收字节数
    int64_t auth_window_ms = 0;     // 鉴权命令 10s 窗口起始时刻
    uint32_t auth_in_window = 0;    // 当前 10s 窗口内鉴权命令次数
    int64_t chat_window_ms = 0;     // 聊天命令 2s 窗口起始时刻
    uint32_t chat_in_window = 0;    // 当前 2s 窗口内聊天次数
    int64_t name_window_ms = 0;     // 查名命令 10s 窗口起始时刻
    uint32_t name_in_window = 0;    // 当前 10s 窗口内查名次数
    std::string ip;                 // 对端 IPv4 字符串
    int64_t limited_since_ms = 0;   // 持续触发帧限流的起始时刻（0 表示未限流）
    int64_t last_rate_err_ms = 0;   // 上次向该连接回复限流错误帧的时刻（用于防错误风暴）
    int64_t idle_credit_ms = 0;     // 服务端主动暂停读所累计的空闲豁免时长（ms）
};

/** 按来源 IP 统计的 2s 建连频率桶。 */
struct IpBucket {
    int64_t window_ms = 0;  // 当前 2s 窗口起始时刻
    uint32_t connects = 0;  // 窗口内建连次数
};

}  // namespace

GatewayConnGuard &GatewayConnGuard::Instance() {
    static GatewayConnGuard g;
    return g;
}

namespace {
/** 保护 g_conns 与 g_ips 的进程内互斥锁（纯内存短临界区，可从 Reactor 线程调用）。 */
std::mutex g_mu;
std::unordered_map<uint64_t, ConnState> g_conns;
std::unordered_map<std::string, IpBucket> g_ips;
}  // namespace

/** 登记新连接并初始化计时窗口，同时刷新 OpsMetrics 的当前 TCP 连接数指标。 */
void GatewayConnGuard::OnConnected(uint64_t conn_id, int fd) {
    ConnState st;
    st.connected_ms = NowMs();
    st.last_rx_ms = st.connected_ms;
    st.frame_window_ms = st.last_rx_ms;
    st.auth_window_ms = st.last_rx_ms;
    st.ip = IpFromFd(fd);
    std::lock_guard<std::mutex> lk(g_mu);
    g_conns[conn_id] = std::move(st);
    OpsMetrics::Instance().SetGatewayTcpConnections(static_cast<int64_t>(g_conns.size()));
}

/** 清理断开连接的状态条目并刷新 TCP 连接数指标（保留来源 IP 桶防止短连重放绕过）。 */
void GatewayConnGuard::OnDisconnected(uint64_t conn_id) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_conns.erase(conn_id);
    OpsMetrics::Instance().SetGatewayTcpConnections(static_cast<int64_t>(g_conns.size()));
}

/** 刷新连接最近收包时刻，避免活跃连接被空闲超时回收。 */
void GatewayConnGuard::NoteActivity(uint64_t conn_id, size_t frame_bytes) {
    const int64_t now = NowMs();
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_conns.find(conn_id);
    if (it == g_conns.end())
        return;
    it->second.last_rx_ms = now;
    (void)frame_bytes;
}

/** 查询连接是否已完成 ClientHello 握手。 */
bool GatewayConnGuard::HelloOk(uint64_t conn_id) const {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_conns.find(conn_id);
    return it != g_conns.end() && it->second.hello_ok;
}

/** 更新连接的 ClientHello 握手状态。 */
void GatewayConnGuard::SetHelloOk(uint64_t conn_id, bool ok) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_conns.find(conn_id);
    if (it == g_conns.end())
        return;
    it->second.hello_ok = ok;
}

/**
 * 来源 IP 建连速率限制：2 秒窗口内默认最多 80 次（可通过 `LUNASERVER_CONNECT_RATE_MAX` 覆盖）。
 * 当 IP 桶数量超过 4096 时顺带惰性清理 60 秒无活动的旧桶，防止内存无限增长。
 */
std::string GatewayConnGuard::CheckConnectRate(int fd) {
    const std::string ip = IpFromFd(fd);
    const int64_t now = NowMs();
    std::lock_guard<std::mutex> lk(g_mu);
    auto &b = g_ips[ip];
    if (now - b.window_ms >= 2000) {
        b.window_ms = now;
        b.connects = 0;
    }
    ++b.connects;
    // 2s 窗口默认 80：允许容量测试 51 连。压测设 LUNASERVER_CONNECT_RATE_MAX。
    uint32_t max_connects = ConnectRateMaxFromEnv(80);
    if (b.connects > max_connects)
        return "ERR_RATE_LIMITED";
    if (g_ips.size() > 4096) {
        for (auto it = g_ips.begin(); it != g_ips.end();) {
            if (now - it->second.window_ms > 60000)
                it = g_ips.erase(it);
            else
                ++it;
        }
    }
    return {};
}

/**
 * 单连接收帧速率与带宽限制（1 秒窗口：最多 120 帧且不超过 512 KiB）。
 * 超限时记录 `limited_since_ms` 供 `RateLimitedTooLong` 判断是否持续刷包并踢断连接。
 */
std::string GatewayConnGuard::CheckFrameRate(uint64_t conn_id, size_t frame_bytes) {
    const int64_t now = NowMs();
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_conns.find(conn_id);
    if (it == g_conns.end())
        return {};
    auto &st = it->second;
    if (now - st.frame_window_ms >= 1000) {
        st.frame_window_ms = now;
        st.frames_in_window = 0;
        st.bytes_in_window = 0;
    }
    ++st.frames_in_window;
    st.bytes_in_window +=
        static_cast<uint32_t>(frame_bytes > 0xffffffffULL ? 0xffffffffULL : frame_bytes);
    st.last_rx_ms = now;
    if (st.frames_in_window > 120 || st.bytes_in_window > 512 * 1024) {
        if (st.limited_since_ms == 0)
            st.limited_since_ms = now;
        return "ERR_RATE_LIMITED";
    }
    st.limited_since_ms = 0;
    return {};
}

/** 限流错误帧发包节流：同一连接每 1000ms 最多回复一次错误包，防止回包放大。 */
bool GatewayConnGuard::AllowRateError(uint64_t conn_id) {
    const int64_t now = NowMs();
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_conns.find(conn_id);
    if (it == g_conns.end())
        return false;
    if (it->second.last_rate_err_ms != 0 && now - it->second.last_rate_err_ms < 1000)
        return false;
    it->second.last_rate_err_ms = now;
    return true;
}

/** 判断连接是否已连续处于帧限流状态达到 `ms` 毫秒（达到后调用方应主动断开）。 */
bool GatewayConnGuard::RateLimitedTooLong(uint64_t conn_id, int64_t ms) {
    const int64_t now = NowMs();
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_conns.find(conn_id);
    if (it == g_conns.end() || it->second.limited_since_ms == 0)
        return false;
    return now - it->second.limited_since_ms >= ms;
}

/** 为因背压/服务端暂停读导致的静默期累加空闲豁免时间，防止误踢正常连接。 */
void GatewayConnGuard::AddIdleCredit(uint64_t conn_id, int64_t paused_ms) {
    if (paused_ms <= 0)
        return;
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_conns.find(conn_id);
    if (it == g_conns.end())
        return;
    it->second.idle_credit_ms += paused_ms;
}

/**
 * 心跳最小间隔校验：已绑定连接采用协议 `HeartbeatMinIntervalMs()`，未绑定连接至少 400ms。
 * 通过后同时刷新 `last_hb_ms` 与 `last_rx_ms`。
 */
std::string GatewayConnGuard::CheckHeartbeatRate(uint64_t conn_id, bool bound) {
    const int64_t now = NowMs();
    const int64_t min_gap = static_cast<int64_t>(gameproto::HeartbeatMinIntervalMs());
    const int64_t gap = bound ? min_gap : (min_gap > 400 ? min_gap : 400);
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_conns.find(conn_id);
    if (it == g_conns.end())
        return "ERR_UNAUTHENTICATED";
    if (it->second.last_hb_ms != 0 && now - it->second.last_hb_ms < gap)
        return "ERR_RATE_LIMITED";
    it->second.last_hb_ms = now;
    it->second.last_rx_ms = now;
    return {};
}

/** 鉴权类命令（Login/Register/Reconnect）限流：单连接 10 秒内最多 20 次。 */
std::string GatewayConnGuard::CheckAuthCommandRate(uint64_t conn_id) {
    const int64_t now = NowMs();
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_conns.find(conn_id);
    if (it == g_conns.end())
        return {};
    auto &st = it->second;
    if (now - st.auth_window_ms >= 10000) {
        st.auth_window_ms = now;
        st.auth_in_window = 0;
    }
    ++st.auth_in_window;
    if (st.auth_in_window > 20)
        return "ERR_RATE_LIMITED";
    return {};
}

/** 聊天发送限流：单连接 2 秒内最多 5 条。 */
std::string GatewayConnGuard::CheckChatRate(uint64_t conn_id) {
    const int64_t now = NowMs();
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_conns.find(conn_id);
    if (it == g_conns.end())
        return {};
    auto &st = it->second;
    if (now - st.chat_window_ms >= 2000) {
        st.chat_window_ms = now;
        st.chat_in_window = 0;
    }
    ++st.chat_in_window;
    if (st.chat_in_window > 5)
        return "ERR_RATE_LIMITED";
    return {};
}

/** 按名查询限流：单连接 10 秒内最多 8 次。 */
std::string GatewayConnGuard::CheckNameQueryRate(uint64_t conn_id) {
    const int64_t now = NowMs();
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_conns.find(conn_id);
    if (it == g_conns.end())
        return {};
    auto &st = it->second;
    if (now - st.name_window_ms >= 10000) {
        st.name_window_ms = now;
        st.name_in_window = 0;
    }
    ++st.name_in_window;
    if (st.name_in_window > 8)
        return "ERR_RATE_LIMITED";
    return {};
}

/** 计算连接从建连至今的存活时长（ms），常用于预鉴权连接超时（Hello/Login 超时）判定。 */
int64_t GatewayConnGuard::ConnectedAgeMs(uint64_t conn_id) const {
    const int64_t now = NowMs();
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_conns.find(conn_id);
    if (it == g_conns.end() || it->second.connected_ms <= 0)
        return 0;
    const int64_t age = now - it->second.connected_ms;
    return age > 0 ? age : 0;
}

/** 判定连接是否已空闲超时（实际静默时间 = `now - last_rx_ms - idle_credit_ms`）；未登记连接视为已超时。 */
bool GatewayConnGuard::IdleExpired(uint64_t conn_id, uint32_t idle_ms) const {
    const int64_t now = NowMs();
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_conns.find(conn_id);
    if (it == g_conns.end())
        return true;
    const int64_t idle = now - it->second.last_rx_ms - it->second.idle_credit_ms;
    return idle >= static_cast<int64_t>(idle_ms);
}

/** 读取连接建立时缓存的对端 IPv4 地址；连接不存在返回空串。 */
std::string GatewayConnGuard::PeerIp(uint64_t conn_id) const {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_conns.find(conn_id);
    if (it == g_conns.end())
        return {};
    return it->second.ip;
}
