#pragma once

/**
 * @file GameTcpGatewayInternal.h
 * @brief GameTcpGateway 各 .cpp 共享的连接回调、本机绑定、移动合并和断线辅助。
 *
 * g_conn_bind 只给断线补偿留 player/token/session/generation。
 * 推送、顶号和粘性路由在 GatewayConnRegistry。RememberBind 同时写这两套表。
 */

#include "GatewayLoginRoute.h"
#include "ReplySink.h"
#include "TcpConnection.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>

namespace game_tcp_gateway_internal {

struct ConnBind {
    uint64_t player_id = 0;
    std::string token;
    std::string session_id;
    uint64_t generation = 0;
};

extern std::shared_mutex g_bind_mu;
extern std::unordered_map<uint64_t, ConnBind> g_conn_bind;
extern std::string g_gateway_id;
extern std::atomic<bool> g_tcp_listening;

void RefreshLiveAges();
void RememberBind(uint64_t conn_id, uint64_t player_id, const std::string &token,
                  const std::string &session_id, uint64_t generation,
                  std::shared_ptr<ReplySink> sink,
                  const gameproto::GatewayLoginRoute *route = nullptr);
void ForgetBind(uint64_t conn_id);
void MarkAuthoritativeLogout(uint64_t conn_id);
bool ConsumeAuthoritativeLogout(uint64_t conn_id);
bool HasAuthoritativeLogout(uint64_t conn_id);
void SendPublicErr(const std::shared_ptr<ReplySink> &sink, uint64_t conn_id, uint64_t seq,
                   const char *code, const char *msg);
void ScheduleIdleCheck(std::weak_ptr<TcpConnection> weak, uint64_t id);
void OnGatewayTcpConnected(const std::shared_ptr<TcpConnection> &c);
void OnGatewayTcpDisconnected(const std::shared_ptr<TcpConnection> &c);

}  // namespace game_tcp_gateway_internal
