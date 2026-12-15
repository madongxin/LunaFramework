#pragma once

/**
 * @file GatewayScene.h
 * @brief Gateway 进图与场景类命令入口（Session Placement → 跨节点迁移 / 同节点路由 → GameLogic）。
 *
 * 命名约定与 GatewayAuth.h 一致：
 * - 不带 Async 后缀为同步阻塞执行（禁止在 Reactor IO 线程直接调用）；
 * - 带 Async 后缀为异步入口，占住玩家串行槽后投递至 RpcWorkerPool 执行。
 *
 * 覆盖六类已绑定地图/场景命令（实现拆分为 GatewayEnterMap.cpp / GatewaySceneActions.cpp / GatewayPortal.cpp）：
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

namespace gateway {

/// 进图与场景类异步完成回调（ok、编码后的完整响应帧、更新后的路由句柄）。
using SceneDone =
    std::function<void(bool ok, std::string response_frame, SessionHandle route)>;

/**
 * @brief 同步进图（阻塞调用线程，禁止在 Reactor IO 线程调用）。
 *
 * 跨 Owner 链路：Resolve → BeginTransfer → Freeze/Export(old) → Bind/Import(new) → Commit → Dispatch → Unbind(old)；
 * 同 Owner 链路：Resolve → UpdatePlayerRoute → Dispatch EnterMap，成功后刷新 *route_out。
 */
bool EnterMap(const SessionHandle &sticky, const std::string &request_payload,
              std::string *response_frame, SessionHandle *route_out);

/**
 * @brief 异步进图入口：占住玩家串行槽位后在 RpcWorkerPool 执行 EnterMap。
 * @note 完成回调 done 直接在工作线程执行（不回玩家队列），避免高并发时回包排队超时。
 */
bool EnterMapAsync(const SessionHandle &sticky, const std::string &request_payload, SceneDone done);

/** 同步查询指定模板地图的分线列表（不修改粘性路由）。 */
bool QueryMapLines(const SessionHandle &sticky, const std::string &request_payload,
                   std::string *response_frame);
/** 异步查询分线列表（工作线程执行，done 经 PlayerSerialQueue::CompleteAsyncInFlight 回调）。 */
bool QueryMapLinesAsync(const SessionHandle &sticky, const std::string &request_payload,
                        SceneDone done);

/** 同步创建副本实例（返回副本实例号与归属 Logic，不修改粘性路由）。 */
bool CreateDungeon(const SessionHandle &sticky, const std::string &request_payload,
                   std::string *response_frame);
/** 异步创建副本实例（工作线程执行，done 经玩家串行队列回调）。 */
bool CreateDungeonAsync(const SessionHandle &sticky, const std::string &request_payload,
                        SceneDone done);

/** 同步切分线（Placement SwitchLine 占位后直接进目标分线，成功后通过 route_out 返回新路由）。 */
bool SwitchLine(const SessionHandle &sticky, const std::string &request_payload,
                std::string *response_frame, SessionHandle *route_out);
/** 异步切分线（工作线程执行，done 经玩家串行队列回调并由调用方 ApplyRoute）。 */
bool SwitchLineAsync(const SessionHandle &sticky, const std::string &request_payload,
                     SceneDone done);

/** 同步满员排队（申请或轮询 queue_token 位置与就绪态，不修改粘性路由）。 */
bool EnqueueMap(const SessionHandle &sticky, const std::string &request_payload,
                std::string *response_frame);
/** 异步满员排队（工作线程执行，done 经玩家串行队列回调）。 */
bool EnqueueMapAsync(const SessionHandle &sticky, const std::string &request_payload,
                     SceneDone done);

/** 同步传送门切图（源 Logic 校验距离 → 目标为副本时先建本 → 释放旧占位 → EnterMap 目标图并输出新路由）。 */
bool InteractPortal(const SessionHandle &sticky, const std::string &request_payload,
                    std::string *response_frame, SessionHandle *route_out);
/** 异步传送门切图（工作线程执行，done 经玩家串行队列回调并由调用方 ApplyRoute）。 */
bool InteractPortalAsync(const SessionHandle &sticky, const std::string &request_payload,
                         SceneDone done);

}  // namespace gateway
