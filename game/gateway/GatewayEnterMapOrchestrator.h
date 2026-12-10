#pragma once

/**
 * @file GatewayEnterMapOrchestrator.h
 * @brief Gateway 进图与场景类命令编排接口（Session Placement → 跨节点迁移 / 同节点路由 → GameLogic）。
 *
 * 覆盖六类已绑定地图/场景命令：
 * - EnterMap       ：进图（同 Logic 直接更新路由并 Dispatch；跨 Logic 执行完整 Transfer 迁移事务）
 * - QueryMapLines  ：只读查询分线列表（不改粘性路由）
 * - CreateDungeon  ：向 Session 申请新建副本实例（不改粘性路由，实际进本走后续 EnterMap）
 * - SwitchLine     ：切分线（先在 Placement 换线占位，再复用 EnterMap 流程进目标分线并刷新路由）
 * - EnqueueMap     ：满员排队取号/查询排队进度（不改粘性路由）
 * - InteractPortal ：传送门交互（先经当前 Logic 校验距离与合法性，必要时建副本，再复用 EnterMap 切图）
 */
#include "SessionHandle.h"

#include <functional>
#include <string>

namespace gameproto {

/**
 * @brief 同步 EnterMap 编排（阻塞调用线程，禁止在 Reactor IO 线程调用）。
 *
 * 跨 Owner 链路：Resolve → BeginTransfer → Freeze/Export(old) → Bind/Import(new) → Commit → Dispatch → Unbind(old)；
 * 同 Owner 链路：Resolve → UpdatePlayerRoute → Dispatch EnterMap，成功后刷新 *route_out。
 */
bool OrchestrateGatewayEnterMap(const SessionHandle &sticky, const std::string &request_payload,
                                std::string *response_frame, SessionHandle *route_out);

/// 进图与场景类异步编排完成回调（ok、编码后的完整响应帧、更新后的路由句柄）。
using GatewayEnterMapDone =
    std::function<void(bool ok, std::string response_frame, SessionHandle route)>;

/**
 * @brief 异步进图入口：占住玩家串行槽位后在 RpcOffloadPool 执行 OrchestrateGatewayEnterMap。
 * @note 完成回调 done 直接在 offload 线程执行（不回玩家队列），避免高并发时回包排队超时。
 */
bool BeginOrchestrateGatewayEnterMap(const SessionHandle &sticky,
                                     const std::string &request_payload, GatewayEnterMapDone done);

/** 同步查询指定模板地图的分线列表（不修改粘性路由）。 */
bool OrchestrateGatewayQueryMapLines(const SessionHandle &sticky,
                                     const std::string &request_payload,
                                     std::string *response_frame);
/** 异步查询分线列表（offload 执行，done 经 PlayerSerialQueue::CompleteAsyncInFlight 回调）。 */
bool BeginOrchestrateGatewayQueryMapLines(const SessionHandle &sticky,
                                          const std::string &request_payload,
                                          GatewayEnterMapDone done);

/** 同步创建副本实例（返回副本实例号与归属 Logic，不修改粘性路由）。 */
bool OrchestrateGatewayCreateDungeon(const SessionHandle &sticky,
                                     const std::string &request_payload,
                                     std::string *response_frame);
/** 异步创建副本实例（offload 执行，done 经玩家串行队列回调）。 */
bool BeginOrchestrateGatewayCreateDungeon(const SessionHandle &sticky,
                                          const std::string &request_payload,
                                          GatewayEnterMapDone done);

/** 同步切分线（Placement SwitchLine 占位后直接编排进目标分线，成功后通过 route_out 返回新路由）。 */
bool OrchestrateGatewaySwitchLine(const SessionHandle &sticky, const std::string &request_payload,
                                  std::string *response_frame, SessionHandle *route_out);
/** 异步切分线（offload 执行，done 经玩家串行队列回调并由调用方 ApplyRoute）。 */
bool BeginOrchestrateGatewaySwitchLine(const SessionHandle &sticky,
                                       const std::string &request_payload,
                                       GatewayEnterMapDone done);

/** 同步满员排队（申请或轮询 queue_token 位置与就绪态，不修改粘性路由）。 */
bool OrchestrateGatewayEnqueueMap(const SessionHandle &sticky, const std::string &request_payload,
                                  std::string *response_frame);
/** 异步满员排队（offload 执行，done 经玩家串行队列回调）。 */
bool BeginOrchestrateGatewayEnqueueMap(const SessionHandle &sticky,
                                       const std::string &request_payload,
                                       GatewayEnterMapDone done);

/** 同步传送门切图（源 Logic 校验距离 → 目标为副本时先建本 → 释放旧占位 → EnterMap 目标图并输出新路由）。 */
bool OrchestrateGatewayInteractPortal(const SessionHandle &sticky,
                                      const std::string &request_payload,
                                      std::string *response_frame, SessionHandle *route_out);
/** 异步传送门切图（offload 执行，done 经玩家串行队列回调并由调用方 ApplyRoute）。 */
bool BeginOrchestrateGatewayInteractPortal(const SessionHandle &sticky,
                                           const std::string &request_payload,
                                           GatewayEnterMapDone done);

}  // namespace gameproto
