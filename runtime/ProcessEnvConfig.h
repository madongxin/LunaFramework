#pragma once

/**
 * @file ProcessEnvConfig.h
 * @brief 进程身份 / 广告地址 / 运行目录等环境变量（阶段 3）
 *
 * 多数调用点对空串/缺省处理不同，本文件提供带注释的统一名字入口；
 * 解析细节保持与历史 getenv 一致（名字与默认值不改）。
 */

#include "EnvConfig.h"

#include <string>

/**
 * 名字: LUNASERVER_INSTANCE_ID
 * 默认: 未设置；作用: 多开实例身份（gw-0/gl-1/sess-0）；实验性: 否
 * 返回原始 getenv（可为 nullptr）；调用方自行判断空串。
 */
inline const char *InstanceIdEnvRaw() { return EnvRaw("LUNASERVER_INSTANCE_ID"); }

/**
 * 名字: LUNASERVER_REDIS_PREFIX
 * 默认: 未设置；作用: Redis key 前缀；实验性: 否
 */
inline const char *RedisPrefixEnvRaw() { return EnvRaw("LUNASERVER_REDIS_PREFIX"); }

/**
 * 名字: LUNASERVER_ADVERTISE_HOST
 * 默认: 未设置（调用方常回退 127.0.0.1）；作用: 对外广告主机名；实验性: 否
 */
inline const char *AdvertiseHostEnvRaw() { return EnvRaw("LUNASERVER_ADVERTISE_HOST"); }

/**
 * 名字: LUNASERVER_PUBLIC_GAME_PORT
 * 默认: 未设置；作用: /api/gateway 返回的公网游戏端口覆盖；实验性: 否
 */
inline const char *PublicGamePortEnvRaw() { return EnvRaw("LUNASERVER_PUBLIC_GAME_PORT"); }

/**
 * 名字: LUNASERVER_RUN_DIR
 * 默认: 未设置；作用: 运行时目录（inventory.tsv 等）；实验性: 否
 */
inline const char *RunDirEnvRaw() { return EnvRaw("LUNASERVER_RUN_DIR"); }

/**
 * 名字: LUNASERVER_SCHEMA_SHA256
 * 默认: 未设置则用编译期 LUNASERVER_SCHEMA_SHA256；作用: 覆盖协议 schema；实验性: 否
 */
inline const char *SchemaSha256EnvRaw() { return EnvRaw("LUNASERVER_SCHEMA_SHA256"); }

/**
 * 名字: LUNASERVER_BUILD_ID
 * 默认: 未设置则用 LUNASERVER_GIT_SHA；作用: Hello 中的服务端 build id；实验性: 否
 */
inline const char *BuildIdEnvRaw() { return EnvRaw("LUNASERVER_BUILD_ID"); }

/**
 * 名字: LUNASERVER_MIN_CLIENT_VERSION
 * 默认: 未设置=不校验；作用: 拒绝过旧客户端版本；实验性: 否
 */
inline const char *MinClientVersionEnvRaw() { return EnvRaw("LUNASERVER_MIN_CLIENT_VERSION"); }

/**
 * 名字: LUNASERVER_PROFILE_DEFAULTS
 * 默认: 未设置；作用: 角色属性默认值配置文件路径；实验性: 否
 */
inline const char *ProfileDefaultsEnvRaw() { return EnvRaw("LUNASERVER_PROFILE_DEFAULTS"); }

/**
 * 名字: LUNASERVER_HTTP_ACCESS_TOKEN
 * 默认: 未设置/空=无配置令牌；作用: HTTP 管理口访问令牌；实验性: 否
 */
inline const char *HttpAccessTokenEnvRaw() { return EnvRaw("LUNASERVER_HTTP_ACCESS_TOKEN"); }

/**
 * 名字: LUNASERVER_MAIL_DELIVER_TOKEN
 * 默认: 未设置；作用: 内部邮件投递令牌；实验性: 否
 */
inline const char *MailDeliverTokenEnvRaw() { return EnvRaw("LUNASERVER_MAIL_DELIVER_TOKEN"); }
