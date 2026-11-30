/**
 * @file ClusterMonitorScrape.cpp
 * @brief 本机 /metrics 抓取与 Prometheus 文本聚合。
 */
#include "bootstrap/ClusterMonitor.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>

std::string ScrapeLocal(int port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return {};
    timeval tv{};
    tv.tv_sec = 0;
    tv.tv_usec = 400000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return {};
    }
    const char *req = "GET /metrics HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    if (::send(fd, req, std::strlen(req), 0) <= 0) {
        ::close(fd);
        return {};
    }
    std::string raw;
    char buf[8192];
    while (raw.size() < 2 * 1024 * 1024) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0)
            break;
        raw.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    const size_t hdr = raw.find("\r\n\r\n");
    if (hdr == std::string::npos)
        return {};
    return raw.substr(hdr + 4);
}

double MetricMax(const std::string &text, const char *name, const char *need) {
    double best = 0;
    bool saw = false;
    size_t pos = 0;
    const std::string key(name);
    while (pos < text.size()) {
        const size_t nl = text.find('\n', pos);
        const std::string line =
            text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = nl == std::string::npos ? text.size() : nl + 1;
        if (line.compare(0, key.size(), key) != 0)
            continue;
        if (line.size() > key.size() && line[key.size()] != ' ' && line[key.size()] != '{')
            continue;
        if (need && line.find(need) == std::string::npos)
            continue;
        const size_t sp = line.rfind(' ');
        if (sp == std::string::npos)
            continue;
        const double v = std::strtod(line.c_str() + sp + 1, nullptr);
        if (!saw || v > best)
            best = v;
        saw = true;
    }
    return saw ? best : 0;
}

double MetricSum(const std::string &text, const char *name, const char *need) {
    double sum = 0;
    size_t pos = 0;
    const std::string key(name);
    while (pos < text.size()) {
        const size_t nl = text.find('\n', pos);
        const std::string line =
            text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = nl == std::string::npos ? text.size() : nl + 1;
        if (line.compare(0, key.size(), key) != 0)
            continue;
        if (line.size() > key.size() && line[key.size()] != ' ' && line[key.size()] != '{')
            continue;
        if (need && line.find(need) == std::string::npos)
            continue;
        const size_t sp = line.rfind(' ');
        if (sp == std::string::npos)
            continue;
        sum += std::strtod(line.c_str() + sp + 1, nullptr);
    }
    return sum;
}

int MetricCount(const std::string &text, const char *name) {
    int n = 0;
    size_t pos = 0;
    const std::string key(name);
    while (pos < text.size()) {
        const size_t nl = text.find('\n', pos);
        const std::string line =
            text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = nl == std::string::npos ? text.size() : nl + 1;
        if (line.compare(0, key.size(), key) != 0)
            continue;
        if (line.size() > key.size() && line[key.size()] != ' ' && line[key.size()] != '{')
            continue;
        ++n;
    }
    return n;
}

// ----- /api/monitor/live：网关在线、出口、Move 等摘要 -----
Json::Value BuildMonitorLiveJson() {
    Json::Value out;
    Json::Value gws(Json::arrayValue);
    double online = 0, hold = 0, silence = 0, p99 = 0, eagain = 0, retrans = 0;
    double rx = 0, tx = 0, sendq = 0, reply_ms = 0, outbox = 0;
    int gw_ok = 0;
    const int ports[] = {8080, 8082};
    const char *names[] = {"gw-0", "gw-1"};
    for (int i = 0; i < 2; ++i) {
        const std::string body = ScrapeLocal(ports[i]);
        Json::Value g;
        g["name"] = names[i];
        g["ok"] = !body.empty();
        if (!body.empty())
            ++gw_ok;
        const double on = MetricSum(body, "lunaserver_online_players", nullptr);
        const double h = MetricMax(body, "lunaserver_latest_move_hold_ms", nullptr);
        const double s = MetricMax(body, "lunaserver_aoi_move_entity_max_silence_ms", nullptr);
        const double p = MetricMax(body, "lunaserver_reply_latency_p99_ms", "kind=\"move\"");
        const double e = MetricSum(body, "lunaserver_tcp_eagain_total", nullptr);
        const double r = MetricMax(body, "lunaserver_host_tcp_retrans_segs_total", nullptr);
        g["online"] = on;
        g["hold_ms"] = h;
        g["silence_ms"] = s;
        g["move_p99_ms"] = p;
        g["eagain"] = e;
        g["retrans"] = r;
        online += on;
        rx += MetricSum(body, "lunaserver_gateway_rx_bytes_total", nullptr);
        tx += MetricSum(body, "lunaserver_gateway_tx_bytes_total", nullptr);
        sendq = std::max(sendq, MetricMax(body, "lunaserver_send_pending_max_bytes", nullptr));
        reply_ms = std::max(
            reply_ms, MetricMax(body, "lunaserver_pkt_stage_max_ms", "stage=\"reply_queue\""));
        outbox += MetricSum(body, "lunaserver_control_outbox_current_frames", nullptr);
        if (h > hold)
            hold = h;
        if (s > silence)
            silence = s;
        if (p > p99)
            p99 = p;
        eagain += e;
        if (r > retrans)
            retrans = r;
        gws.append(g);
    }
    std::string session = ScrapeLocal(8093);
    if (session.empty())
        session = ScrapeLocal(8096);
    out["gateways"] = gws;
    out["gateway_ok"] = gw_ok;
    out["online"] = online;
    out["hold_ms"] = hold;
    out["silence_ms"] = silence;
    out["move_p99_ms"] = p99;
    out["eagain"] = eagain;
    out["retrans"] = retrans;
    out["rx_bytes"] = rx;
    out["tx_bytes"] = tx;
    out["send_pending_bytes"] = sendq;
    out["reply_queue_ms"] = reply_ms;
    out["outbox_frames"] = outbox;
    out["session_online"] = MetricMax(session, "lunaserver_session_online_players", nullptr);
    out["line_count"] = MetricCount(session, "lunaserver_map_line_occupancy");
    out["line_players"] = MetricSum(session, "lunaserver_map_line_occupancy", nullptr);
    out["dungeon_count"] = MetricCount(session, "lunaserver_map_dungeon_occupancy");
    out["dungeon_players"] = MetricSum(session, "lunaserver_map_dungeon_occupancy", nullptr);
    return out;
}
