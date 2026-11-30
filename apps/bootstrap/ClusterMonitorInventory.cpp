/**
 * @file ClusterMonitorInventory.cpp
 * @brief 进程清单、本机探活与 /api/cluster JSON。
 */
#include "bootstrap/ClusterMonitor.h"
#include "bootstrap/AdminHttpUtil.h"
#include "FormalMode.h"
#include "HealthDeps.h"
#include "LunaServerPaths.h"
#include "ProcessEnvConfig.h"
#include "ServiceHealth.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

std::string InventoryTsvPath() {
    if (const char *run = RunDirEnvRaw()) {
        if (*run)
            return std::string(run) + "/inventory.tsv";
    }
    std::string formal;
    if (LunaServerPaths::ResolveProjectSubdir("run/formal", &formal))
        return formal + "/inventory.tsv";
    return "";
}

bool PidAlive(int pid) {
    if (pid <= 0)
        return false;
    return ::kill(pid, 0) == 0;
}

std::string ProcComm(int pid) {
    std::string s = ReadFile("/proc/" + std::to_string(pid) + "/comm");
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
        s.pop_back();
    return s;
}

int64_t ProcRssKb(int pid) {
    const std::string st = ReadFile("/proc/" + std::to_string(pid) + "/status");
    const auto pos = st.find("VmRSS:");
    if (pos == std::string::npos)
        return 0;
    return std::strtoll(st.c_str() + pos + 6, nullptr, 10);
}

int HttpGetLocal(int port, const char *path, int timeout_ms, std::string *body) {
    if (port <= 0 || !path)
        return 0;
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return 0;
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return 0;
    }
    std::ostringstream req;
    req << "GET " << path << " HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    const std::string s = req.str();
    if (::send(fd, s.data(), s.size(), 0) < 0) {
        ::close(fd);
        return 0;
    }
    std::string raw;
    char buf[2048];
    while (true) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0)
            break;
        raw.append(buf, static_cast<size_t>(n));
        if (raw.size() > 65536)
            break;
    }
    ::close(fd);
    int status = 0;
    if (raw.size() >= 12 && raw.compare(0, 5, "HTTP/") == 0)
        status = std::atoi(raw.c_str() + 9);
    const auto hdr_end = raw.find("\r\n\r\n");
    if (body) {
        if (hdr_end != std::string::npos)
            *body = raw.substr(hdr_end + 4);
        else
            *body = raw;
    }
    return status;
}

int ParseHttpPort(const std::string &field) {
    if (field.empty() || field == "-")
        return 0;
    const auto colon = field.rfind(':');
    if (colon != std::string::npos)
        return std::atoi(field.c_str() + colon + 1);
    return std::atoi(field.c_str());
}

struct ClusterProc {
    std::string role, iid, rpc, comm, live_detail, ready_detail;
    int pid = 0;
    int http_port = 0;
    int game_port = 0;
    int64_t rss_kb = 0;
    int live_http = 0;
    int ready_http = 0;
    bool alive = false;
    bool live = false;
    bool ready = false;
    std::string git_sha;
};

std::string JsonStringField(const std::string &body, const char *key) {
    const std::string pat = std::string("\"") + key + "\":\"";
    const auto pos = body.find(pat);
    if (pos == std::string::npos)
        return "";
    const auto begin = pos + pat.size();
    const auto end = body.find('"', begin);
    if (end == std::string::npos)
        return "";
    return body.substr(begin, end - begin);
}

void ProbeClusterProc(ClusterProc *p) {
    if (!p || !p->alive)
        return;
    if (p->pid == ::getpid()) {
        p->git_sha = JsonStringField(ServiceHealth::Instance().VersionJson(), "git_sha");
        p->live = ServiceHealth::Instance().IsLive(30);
        const HealthDepsResult deps = EvaluateHealthDeps(ServiceHealth::Instance().service());
        p->ready = ServiceHealth::Instance().ready() && deps.ok;
        p->live_detail = "self";
        p->ready_detail = deps.detail;
        p->live_http = p->live ? 200 : 503;
        p->ready_http = p->ready ? 200 : 503;
        return;
    }
    if (p->http_port <= 0)
        return;
    std::string body;
    // ready 路径可能同步 Ping GameDB（约 800ms），超时过短会误报未就绪
    p->live_http = HttpGetLocal(p->http_port, "/health/live", 1500, &body);
    p->live = (p->live_http == 200);
    p->live_detail = body.size() > 240 ? body.substr(0, 240) : body;
    body.clear();
    p->ready_http = HttpGetLocal(p->http_port, "/health/ready", 1500, &body);
    p->ready = (p->ready_http == 200);
    p->ready_detail = body.size() > 240 ? body.substr(0, 240) : body;
    body.clear();
    if (HttpGetLocal(p->http_port, "/api/version", 800, &body) == 200)
        p->git_sha = JsonStringField(body, "git_sha");
}


// ----- /api/cluster：进程表 + alive/ready 汇总 -----
Json::Value BuildClusterStatusJson() {
    Json::Value out;
    out["ok"] = true;
    const std::string path = InventoryTsvPath();
    out["inventory"] = path;
    std::vector<ClusterProc> rows;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        std::istringstream iss(line);
        std::string role, iid, pid_s, rpc, http, game;
        if (!(iss >> role >> iid >> pid_s >> rpc >> http >> game))
            continue;
        ClusterProc p;
        p.role = role;
        p.iid = iid;
        p.pid = std::atoi(pid_s.c_str());
        p.rpc = rpc;
        p.http_port = ParseHttpPort(http);
        p.game_port = ParseHttpPort(game);
        p.alive = PidAlive(p.pid);
        p.comm = p.alive ? ProcComm(p.pid) : "";
        p.rss_kb = p.alive ? ProcRssKb(p.pid) : 0;
        rows.push_back(std::move(p));
    }
    std::vector<std::thread> workers;
    workers.reserve(rows.size());
    for (auto &p : rows)
        workers.emplace_back([&p]() { ProbeClusterProc(&p); });
    for (auto &t : workers)
        t.join();
    Json::Value procs(Json::arrayValue);
    int alive_n = 0, live_n = 0, ready_n = 0;
    for (const auto &r : rows) {
        Json::Value p;
        p["role"] = r.role;
        p["instance_id"] = r.iid;
        p["pid"] = r.pid;
        p["alive"] = r.alive;
        p["rpc_addr"] = r.rpc;
        p["http_port"] = r.http_port;
        p["game_port"] = r.game_port;
        p["comm"] = r.comm;
        p["rss_kb"] = static_cast<Json::Int64>(r.rss_kb);
        p["live"] = r.live;
        p["ready"] = r.ready;
        p["live_http"] = r.live_http;
        p["ready_http"] = r.ready_http;
        p["live_detail"] = r.live_detail;
        p["ready_detail"] = r.ready_detail;
        p["git_sha"] = r.git_sha;
        if (r.alive)
            ++alive_n;
        if (r.live)
            ++live_n;
        if (r.ready)
            ++ready_n;
        procs.append(p);
    }
    const int n = static_cast<int>(rows.size());
    out["process_n"] = n;
    out["alive_n"] = alive_n;
    out["live_n"] = live_n;
    out["ready_n"] = ready_n;
    // 期望数=inventory 行数（不再写死 9）；空 inventory 时为 0
    out["expected_n"] = n;
    out["all_alive"] = (n > 0 && alive_n == n);
    out["all_ready"] = (n > 0 && ready_n == n);
    out["processes"] = procs;
    if (n == 0) {
        out["ok"] = false;
        out["error"] = "inventory.tsv empty or missing";
    }
    return out;
}

