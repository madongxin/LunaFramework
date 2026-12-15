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

/**
 * @brief Gateway 侧 Push bRPC 服务实现（仅监听内网端口，不对外网暴露）。
 *
 * 所有 RPC 均运行在 bRPC bthread 中：仅做准入校验、序号编排与封帧，
 * 真正的 socket 写入与关闭由 `GatewayConnRegistry` 转发回连接所属 EventLoop 线程。
 */
class GatewayPushServiceImpl : public gwpush::GatewayPushService {
public:
    /** 接收 GameLogic 定向推送批次：校验 gateway_instance_id 与会话 fence 后分发至对应发送通路。 */
    void PushBatch(::google::protobuf::RpcController *controller,
                   const ::gwpush::PushBatchRequest *request, ::gwpush::PushBatchResponse *response,
                   ::google::protobuf::Closure *done) override;

    /** 接收 Session/GameLogic 的踢下线指令：向匹配旧连接发送 `session_replaced` 并延迟关闭。 */
    void KickConnection(::google::protobuf::RpcController *controller,
                        const ::gwpush::KickConnectionRequest *request,
                        ::gwpush::KickConnectionResponse *response,
                        ::google::protobuf::Closure *done) override;
};

/** Gateway 进程内 Push bRPC Server 生命周期管理单例。 */
class GatewayPushServer {
public:
    static GatewayPushServer &Instance();

    /** 启动内网 Push bRPC 监听（幂等；已运行时直接返回 true）。 */
    bool Start(const std::string &listen_addr, int idle_timeout_sec = 30);
    /** 停止监听并等待所有在途 bRPC 回调结束（Stop + Join）。 */
    void Stop();
    /** 服务是否正在运行。 */
    bool running() const { return running_; }
    /** 当前实际监听的内网地址（如 `127.0.0.1:9001`）。 */
    const std::string &listen_addr() const { return listen_addr_; }
    /** 注入本机 `gateway_instance_id`，用于 PushBatch 入口防误投校验。 */
    void set_gateway_instance_id(const std::string &id) { gateway_instance_id_ = id; }
    /** 读取本机 `gateway_instance_id`。 */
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
