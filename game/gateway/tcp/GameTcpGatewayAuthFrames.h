#pragma once

#include "GatewayConnRegistry.h"

#include <memory>
#include <string>

class TcpConnection;
class ReplySink;

namespace game_tcp_gateway_internal {

/** Gateway 自行编排认证帧，不转入通用业务分发。 */
bool HandleGatewayAuthPayload(const std::shared_ptr<TcpConnection> &conn,
                              const std::shared_ptr<ReplySink> &tcp_sink, bool bound,
                              const GatewayConnRegistry::Bind &sticky, const std::string &frame,
                              const char *pkt_kind);

}  // namespace game_tcp_gateway_internal
