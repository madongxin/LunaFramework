#pragma once

/**
 * @file SessionBrpcServer.h
 * @brief Session 进程 brpc Server 启动封装（同进程挂载 AuthServiceImpl + SessionServiceImpl）
 *
 * 默认监听 127.0.0.1；Formal 下受 EvaluateListenBind 约束。
 * AuthService（auth.proto）与 SessionService（session.proto）在逻辑与 proto 上严格分离，
 * 当前在 `session` 二进制内同进程托管以降低 MVP 运维复杂度，按需可拆分为独立进程。
 */
#include <memory>
#include <string>

namespace brpc {
class Server;
}

class SessionServiceImpl;
class AuthServiceImpl;

/** Session 进程同时承载 AuthService + SessionService（逻辑分离、同二进制）。 */
class SessionBrpcServer {
public:
    static SessionBrpcServer &Instance();
    bool StartFromConfig();
    bool Start(const std::string &listen_addr, int idle_timeout_sec = 30);
    void Stop();
    bool running() const { return running_; }
    const std::string &listen_addr() const { return listen_addr_; }

private:
    SessionBrpcServer() = default;
    ~SessionBrpcServer();
    std::unique_ptr<brpc::Server> server_;
    std::unique_ptr<SessionServiceImpl> service_;
    std::unique_ptr<AuthServiceImpl> auth_service_;
    std::string listen_addr_;
    bool running_ = false;
};
