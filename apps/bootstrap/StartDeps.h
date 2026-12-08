#pragma once

#include <string>

class EventLoop;

/**
 * 启动依赖初始化（在创建主 EventLoop 之后、起 brpc / 管理 HTTP 之前）。
 * 与 StartRoles（起各角色 brpc 服务）分工：这里只准备 MySQL/Redis/RocksDB 与角色门禁。
 */

/** AOI 回调、Formal 禁非 gamedb 直连 MySQL、ServiceHealth；缺 brpc 时角色启动失败。 */
bool BootstrapPrepareRole(const std::string &role, int http_port);

/**
 * MySQL 连接池上的 Store / Metrics / Mail 与 Schema 版本校验；Formal 下非 gamedb 会跳过。
 * @return Schema 强校验失败返回 false（阻止启动）；其他情况返回 true。
 */
bool BootstrapInitMysql(EventLoop *loop, const std::string &role);

/**
 * Redis：SessionStore / PlacementStore / PushReplay + 可选 Registry。
 * @return Formal 下必需角色初始化失败时为 false；非正式仅打 WARN 仍返回 true。
 */
bool BootstrapInitRedis(const std::string &role);

/** RocksDB demo KV（仅 role=all）。 */
void BootstrapInitRocksdb(const std::string &role);
