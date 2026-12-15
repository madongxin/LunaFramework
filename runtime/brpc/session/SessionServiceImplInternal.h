#pragma once

/**
 * @file SessionServiceImplInternal.h
 * @brief SessionServiceImpl 各拆分子单元共享的内部辅助声明（仅 runtime/brpc 内部使用）。
 */
namespace session_service_internal {

/**
 * 热路径刷新健康 GameLogic 列表（带 1 秒互斥节流，避免高频 RPC 重复扫 Redis/注册表）。
 * 由 SessionServiceImpl.cpp 定义，供会话签发（AcquireSession）与场景解析（ResolveOrCreateMap）共享。
 */
void RefreshHealthyLogicOwnersHot();

}  // namespace session_service_internal
