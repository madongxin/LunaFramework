#pragma once

/**
 * @file GatewayPushServer.h
 * @brief Gateway 进程内的 Push brpc 服务，收 GameLogic 的 PushBatch 和 KickConnection。
 *
 * 这两个 RPC 跑在 brpc 线程。按 session 查本机连接，Admit 之后才写发送路径。
 * 真正 write 必须回到该连接的 EventLoop。
 */
#include "gateway_push.pb.h"

#include <memory>
#include <string>

namespace brpc {
class Server;
}

class GatewayPushServiceImpl : public gwpush::GatewayPushService {
public:
    void PushBatch(::google::protobuf::RpcController *controller,
                   const ::gwpush::PushBatchRequest *request, ::gwpush::PushBatchResponse *response,
                   ::google::protobuf::Closure *done) override;
    void KickConnection(::google::protobuf::RpcController *controller,
                        const ::gwpush::KickConnectionRequest *request,
                        ::gwpush::KickConnectionResponse *response,
                        ::google::protobuf::Closure *done) override;
};

class GatewayPushServer {
public:
    static GatewayPushServer &Instance();
    bool Start(const std::string &listen_addr, int idle_timeout_sec = 30);
    void Stop();
    bool running() const { return running_; }
    const std::string &listen_addr() const { return listen_addr_; }
    void set_gateway_instance_id(const std::string &id) { gateway_instance_id_ = id; }
    const std::string &gateway_instance_id() const { return gateway_instance_id_; }

private:
    GatewayPushServer() = default;
    ~GatewayPushServer();
    std::unique_ptr<brpc::Server> server_;
    std::unique_ptr<GatewayPushServiceImpl> service_;
    std::string listen_addr_;
    std::string gateway_instance_id_;
    bool running_ = false;
};
