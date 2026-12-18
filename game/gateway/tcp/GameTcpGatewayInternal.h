#pragma once

/**
 * @file GameTcpGatewayInternal.h
 * @brief GameTcpGateway 各 .cpp 共享的内部接口：连接回调、本机双绑定表、AOI 移动合并与断线补偿。
 *
 * 模块分工：
 * - GameTcpGateway.cpp          ：TcpServer 生命周期、监听启动与停止。
 * - GameTcpGatewayOnMessage.cpp ：入站拆帧、分发顺序与业务转发。
 * - GameTcpGatewayControlFrames.cpp：握手、心跳与推送确认。
 * - GameTcpGatewayAuthFrames.cpp：认证帧准入、编排与回包。
 * - GameTcpGatewayInternal.cpp  ：本机绑定表、移动槽登记、事件合并与缓冲排空回调。
 * - GameTcpGatewayMoveFlush.cpp ：移动合帧、慢连接处理与写入确认。
 * - GameTcpGatewaySend.cpp      ：下行帧写入、跨线程调度和连接绑定。
 * - GameTcpGatewayLifecycle.cpp ：建连、空闲检查与断线补偿。
 *
 * 双绑定表设计（切勿混用）：
 * 1. g_conn_bind（本文件）：按 conn_id 存储最小会话身份（player/token/session/generation），
 *    仅供断线回调 OnGatewayTcpDisconnected 发起 MarkDisconnected / FlushBag 补偿，
 *    以及 MoveLayer 判断观察者自身 ID。
 * 2. GatewayConnRegistry：存储推送回调、顶号关连接回调、粘性 GameLogic/Map 路由，
 *    供下行推送、顶号踢人与业务路由查询。
 * RememberBind 会同时写入两套表；ForgetBind / MarkAuthoritativeLogout 会同时摘除两套表。
 *
 * 锁顺序注意：
 * - g_bind_mu 是非递归 std::shared_mutex。RememberBind / ForgetBind / MarkAuthoritativeLogout
 *   内部都会主动加写锁，调用方严禁在已持有 g_bind_mu 时调用它们，否则会立刻自锁。
 */

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>

class ReplySink;
class TcpConnection;
namespace gameproto {
struct GatewayLoginRoute;
}

namespace game_tcp_gateway_internal {

/**
 * @brief 单条已登录 TCP 连接的最小会话绑定快照（存于 g_conn_bind）。
 *
 * 登录或重连落地时由 RememberBind 写入；连接断开时拷出到栈上，
 * 以便释放 g_bind_mu 后异步通知 Session / GameLogic 做断线补偿。
 */
struct ConnBind {
    uint64_t player_id = 0;   ///< 已认证的玩家 ID（0 表示连接尚未登录绑定）
    std::string token;        ///< 当前会话的 fence_token，用于 Session/Logic 防旧连接覆盖
    std::string session_id;   ///< 当前会话唯一 ID，用于区分新旧会话与推送回放裁剪
    uint64_t generation = 0;  ///< 会话单调递增值；顶号或重连递增，用于拒绝迟到的旧连接断线/解绑
};

/// 保护 g_conn_bind 与内部 g_authoritative_logout 的非递归读写锁。
extern std::shared_mutex g_bind_mu;
/// conn_id -> ConnBind 映射表（仅用于断线补偿和观察者身份识别，推送路由请查 GatewayConnRegistry）。
extern std::unordered_map<uint64_t, ConnBind> g_conn_bind;
/// 当前 Gateway 实例 ID（例如 "gw-0"），写入路由、Session 绑定与日志。
extern std::string g_gateway_id;
/// TCP 监听是否已就绪（供健康检查 /ready 与单测查询）。
extern std::atomic<bool> g_tcp_listening;

/** 周期刷新全局 AOI 待发静默时长与停放等待时长指标（由 Gateway 主循环每秒调用）。 */
void RefreshLiveAges();

// 连接排空时先更新移动槽，再按原顺序通知控制队列和可靠队列。
void OnBoundConnDrained(const std::weak_ptr<TcpConnection> &weak_conn, uint64_t conn_id);

// 发送入口只区分可合并的纯移动帧与需要立即处理的帧。
bool OfferCoalescedMove(const std::shared_ptr<TcpConnection> &c, const std::string &frame,
                        bool *batchable = nullptr);
void ForgetUrgentAoiFrame(const std::shared_ptr<TcpConnection> &live, const std::string &frame);
/** 切线/传送门切换地图实例后清理旧地图观察者坐标，防跨图误分层。 */
void OnConnMapRouteChanged(uint64_t conn_id, uint64_t map_instance_id, uint64_t route_version);
/** 重连或同 conn_id 绑定新会话时重置观察者坐标与代次（调用方不得持有 slot->mu）。 */
void ResetMoveSlotForBind(uint64_t conn_id, uint64_t generation);

/**
 * @brief 登录或重连成功后登记本机双绑定表，并为 Registry 挂接发送/关闭/定时器回调。
 * @note 内部加 g_bind_mu 写锁，调用方不可在持锁状态下调用。
 */
void RememberBind(uint64_t conn_id, uint64_t player_id, const std::string &token,
                  const std::string &session_id, uint64_t generation,
                  std::shared_ptr<ReplySink> sink,
                  const gameproto::GatewayLoginRoute *route = nullptr);

/**
 * @brief 摘除指定连接的两套绑定表，并清理可靠队列、控制回包队列和 AOI 移动合并槽。
 * @note 内部加 g_bind_mu 写锁；断线回调必须先释放 g_bind_mu 再调用本函数。
 */
void ForgetBind(uint64_t conn_id);

/**
 * @brief 主动 Logout 确认 Logic 与 Session 均成功后调用：记入权威登出集合并清理本地绑定。
 *
 * 随后客户端关闭 TCP 触发 OnGatewayTcpDisconnected 时，会消费该标记并跳过 MarkDisconnected，
 * 避免把刚刚彻底登出的 Session 错误地写回 DISCONNECTED 宽限态。
 */
void MarkAuthoritativeLogout(uint64_t conn_id);

/** 原子查询并移除 conn_id 的权威登出标记；返回 true 表示该连接此前已完成权威 Logout。 */
bool ConsumeAuthoritativeLogout(uint64_t conn_id);

/** 只读检查 conn_id 是否已完成权威 Logout（用于重复 LogoutReq 直接幂等返回 already offline）。 */
bool HasAuthoritativeLogout(uint64_t conn_id);

/** 编码并向客户端发送标准公共错误响应帧（携带 error_code、message 与请求 seq）。 */
void SendPublicErr(const std::shared_ptr<ReplySink> &sink, uint64_t conn_id, uint64_t seq,
                   const char *code, const char *msg);

/** 在连接所属的 EventLoop 上挂载 0.5s 周期空闲与未绑定超时检测（20s 未登录自动断开）。 */
void ScheduleIdleCheck(std::weak_ptr<TcpConnection> weak, uint64_t id);

/** TcpServer 建连回调（可能在 accept 线程）：执行摘流/限流门禁、登记 AuthFlow 与空闲检查。 */
void OnGatewayTcpConnected(const std::shared_ptr<TcpConnection> &c);

/** TcpServer 断线回调（在连接所属 IO 线程）：清理本地状态并异步触发断线宽限、Logic 解绑与刷包。 */
void OnGatewayTcpDisconnected(const std::shared_ptr<TcpConnection> &c);

}  // namespace game_tcp_gateway_internal
