#include "ConfigLineTrim.h"
#include <utility>
/**
 * @file SessionBrpcServer.cpp
 * @brief SessionBrpcServer 实现：注册 SessionServiceImpl 并 Start
 */
#include "SessionBrpcServer.h"

#include "AuthServiceImpl.h"
#include "AuthTokenStore.h"
#include "BrpcSslUtil.h"
#include "LunaServerPaths.h"
#include "Logging.h"
#include "OpsMetrics.h"
#include "PlacementStore.h"
#include "SessionServiceImpl.h"
#include "SessionStore.h"

#include <brpc/server.h>
#include <bthread/bthread.h>

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <vector>

namespace {

std::string Trim(std::string s) { return ConfigLineTrim(std::move(s)); }

std::vector<std::string> SplitCsv(const std::string &s) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    std::string item;
    while (std::getline(ss, item, ',')) {
        item = Trim(item);
        if (!item.empty())
            out.push_back(item);
    }
    return out;
}

bool ParseSessionConfig(const std::string &path, std::string *listen_addr, int *idle,
                        std::vector<std::string> *logic_ids) {
    std::ifstream in(path);
    if (!in)
        return false;
    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#')
            continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = Trim(line.substr(0, eq));
        const std::string val = Trim(line.substr(eq + 1));
        if (key == "listen_addr")
            *listen_addr = val;
        else if (key == "idle_timeout_sec")
            *idle = std::atoi(val.c_str());
        else if (key == "logic_instance_ids" && logic_ids)
            *logic_ids = SplitCsv(val);
    }
    return !listen_addr->empty();
}

const std::string &SessionCnf() {
    static std::string path = "../config/session.cnf";
    static bool once = false;
    if (!once) {
        once = true;
        std::string resolved;
        if (LunaServerPaths::ResolveProjectSubdir("config/session.cnf", &resolved))
            path = std::move(resolved);
    }
    return path;
}

}  // namespace

SessionBrpcServer &SessionBrpcServer::Instance() {
    static SessionBrpcServer g;
    return g;
}

SessionBrpcServer::~SessionBrpcServer() { Stop(); }

bool SessionBrpcServer::StartFromConfig() {
    std::string addr = "0.0.0.0:8401";
    int idle = 30;
    std::vector<std::string> logic_ids;
    if (!ParseSessionConfig(SessionCnf(), &addr, &idle, &logic_ids))
        LOG_WARN << "SessionBrpcServer: default listen, cannot parse " << SessionCnf();
    if (!logic_ids.empty()) {
        IPlacementStore &placement_4 = PlacementStore::Instance();
        placement_4.SetLogicOwners(logic_ids, false);
        ISessionStore &sessions_6 = SessionStore::Instance();
        sessions_6.SetLogicInstanceIds(std::move(logic_ids), true);
    }
    AuthTokenStore::Instance().InitFromConfig();
    ISessionStore &sessions_5 = SessionStore::Instance();
        IPlacementStore &placement_3 = PlacementStore::Instance();
        ISessionStore &sessions_4 = SessionStore::Instance();
    if (sessions_5.Available())
        placement_3.InitFromSessionPrefix(sessions_4.key_prefix());
    return Start(addr, idle);
}

bool SessionBrpcServer::Start(const std::string &listen_addr, int idle_timeout_sec) {
    if (running_)
        return true;
    // 端口覆盖启动时也加载 logic owners / Placement
    {
        std::vector<std::string> logic_ids;
        std::string addr_unused;
        int idle_unused = 30;
        if (ParseSessionConfig(SessionCnf(), &addr_unused, &idle_unused, &logic_ids) &&
            !logic_ids.empty()) {
            IPlacementStore &placement_2 = PlacementStore::Instance();
            placement_2.SetLogicOwners(logic_ids, false);
            ISessionStore &sessions_3 = SessionStore::Instance();
            sessions_3.SetLogicInstanceIds(logic_ids, true);
        }
        ISessionStore &sessions_2 = SessionStore::Instance();
            IPlacementStore &placement_1 = PlacementStore::Instance();
            ISessionStore &sessions_1 = SessionStore::Instance();
        if (sessions_2.Available())
            placement_1.InitFromSessionPrefix(sessions_1.key_prefix());
    }
    server_ = std::make_unique<brpc::Server>();
    service_ = std::make_unique<SessionServiceImpl>();
    auth_service_ = std::make_unique<AuthServiceImpl>();
    if (server_->AddService(service_.get(), brpc::SERVER_DOESNT_OWN_SERVICE) != 0) {
        LOG_ERROR << "SessionBrpcServer: AddService Session failed";
        return false;
    }
    if (server_->AddService(auth_service_.get(), brpc::SERVER_DOESNT_OWN_SERVICE) != 0) {
        LOG_ERROR << "SessionBrpcServer: AddService Auth failed";
        return false;
    }
    brpc::ServerOptions options;
    options.idle_timeout_sec = idle_timeout_sec;
    BrpcSslUtil::SslFiles ssl;
    BrpcSslUtil::LoadFromCnf(SessionCnf(), &ssl);
    if (BrpcSslUtil::ApplyServer(&options, ssl))
        LOG_INFO << "SessionBrpcServer SSL enabled cert=" << ssl.cert;
    if (server_->Start(listen_addr.c_str(), &options) != 0) {
        LOG_ERROR << "SessionBrpcServer: Start failed addr=" << listen_addr;
        return false;
    }
    listen_addr_ = listen_addr;
    running_ = true;
    IOpsMetrics &ops_1 = OpsMetrics::Instance();
    ops_1.SetBrpcWorkerThreads(bthread_getconcurrency());
    LOG_INFO << "SessionBrpcServer(+Auth) listening on " << listen_addr_;
    return true;
}

void SessionBrpcServer::Stop() {
    if (!server_)
        return;
    server_->Stop(0);
    server_->Join();
    server_.reset();
    service_.reset();
    auth_service_.reset();
    running_ = false;
}
