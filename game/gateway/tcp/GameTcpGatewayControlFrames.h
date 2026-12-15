#pragma once

#include "GatewayConnRegistry.h"

#include <chrono>
#include <memory>
#include <string>

class TcpConnection;
class ReplySink;
namespace game { class GameRequest; }

namespace game_tcp_gateway_internal {

// 只处理由 Gateway 本地应答的控制帧。分发顺序与后续转发由 DispatchOneFrame 决定。
void HandleClientHelloFrame(const std::shared_ptr<TcpConnection> &conn,
                            const std::shared_ptr<ReplySink> &tcp_sink,
                            const game::GameRequest &peek);

void HandleHeartbeatFrame(const std::shared_ptr<TcpConnection> &conn,
                          const std::shared_ptr<ReplySink> &tcp_sink, const game::GameRequest &peek,
                          bool bound, std::chrono::steady_clock::time_point handler_t0);

bool HandlePushAckFrame(const std::shared_ptr<TcpConnection> &conn,
                        const std::shared_ptr<ReplySink> &tcp_sink,
                        const GatewayConnRegistry::Bind &sticky, const std::string &frame,
                        std::chrono::steady_clock::time_point handler_t0);

}  // namespace game_tcp_gateway_internal
