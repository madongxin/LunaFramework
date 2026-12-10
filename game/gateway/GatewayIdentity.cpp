/**
 * @file GatewayIdentity.cpp
 * @brief GatewayIdentity 实现：配置/环境解析与 Redis claim（SET NX + TTL 续约）
 *
 * Resolve 优先级：已 Set > LUNASERVER_INSTANCE_ID > gateway.cnf。
 * ClaimOrFail/RenewClaim 在无 Redis 时降级为非空校验。
 */

#include "GatewayIdentityLuaEmbed.h"
#include "GatewayIdentity.h"

#include "FormalMode.h"
#include "Logging.h"

#include <cstdlib>
#include <fstream>
#include <sstream>

#include "RedisPool.h"
#include "ProcessEnvConfig.h"

namespace {

/** Redis 中 `gw_claim:<instance_id>` 键的默认租约时长（秒），需周期性 RenewClaim 续约。 */
constexpr int kClaimTtlSec = 120;

/** 去除配置项首尾空白（含行尾 `\r`/`\n`/空格 与行首空格/tab），与 ConfigLineTrim 略有差异。 */
std::string Trim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' '))
        s.pop_back();
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t'))
        ++i;
    return s.substr(i);
}

/** 依次尝试读取 `../config/gateway.cnf` 与 `config/gateway.cnf` 中的 `gateway_instance_id`。 */
std::string ReadGatewayCnfInstanceId() {
    const char *paths[] = {"../config/gateway.cnf", "config/gateway.cnf", nullptr};
    for (int i = 0; paths[i]; ++i) {
        std::ifstream in(paths[i]);
        if (!in)
            continue;
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#')
                continue;
            const auto eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            if (Trim(line.substr(0, eq)) != "gateway_instance_id")
                continue;
            return Trim(line.substr(eq + 1));
        }
    }
    return {};
}

/**
 * 解析 Redis 键前缀（保证以 `:` 结尾）：
 * 优先级：环境变量 `LUNASERVER_REDIS_PREFIX` > `redis.cnf` 中的 `key_prefix` > 默认 `lunaserver:dev:`。
 */
std::string ReadRedisKeyPrefix() {
    if (const char *env = RedisPrefixEnvRaw()) {
        if (*env) {
            std::string p = env;
            if (!p.empty() && p.back() != ':')
                p.push_back(':');
            return p;
        }
    }
    const char *paths[] = {"../config/redis.cnf", "config/redis.cnf", nullptr};
    for (int i = 0; paths[i]; ++i) {
        std::ifstream in(paths[i]);
        if (!in)
            continue;
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#')
                continue;
            const auto eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            if (Trim(line.substr(0, eq)) != "key_prefix")
                continue;
            std::string p = Trim(line.substr(eq + 1));
            if (!p.empty() && p.back() != ':')
                p.push_back(':');
            return p;
        }
    }
    return "lunaserver:dev:";
}

/** 检查 ID 是否为已废弃的监听地址派生形态（如 `gw:0.0.0.0:8081`），此类 ID 在多机部署下必然冲突。 */
bool LooksLikeListenDerived(const std::string &id) {
    // 禁止历史形态：gw:0.0.0.0:8081 / gw:127.0.0.1:8081
    return id.rfind("gw:", 0) == 0;
}

}  // namespace

GatewayIdentity &GatewayIdentity::Instance() {
    static GatewayIdentity g;
    return g;
}

void GatewayIdentity::Set(const std::string &id) { id_ = id; }

/** 拼装本实例在 Redis 中的互斥占用键：`<key_prefix>gw_claim:<gateway_instance_id>`。 */
std::string GatewayIdentity::ClaimKey() const { return ReadRedisKeyPrefix() + "gw_claim:" + id_; }

/**
 * 解析并校验本进程唯一 `gateway_instance_id`。
 * - 优先级：已显式 Set > 环境变量 `LUNASERVER_INSTANCE_ID` > `gateway.cnf`；
 * - 若均未配置：FORMAL 模式下 fail-closed 返回 false，非 FORMAL 模式降级为 `gw-0`；
 * - 拒绝 `gw:` 前缀的监听地址派生形态以及包含 `0.0.0.0` 的非法 ID。
 */
bool GatewayIdentity::Resolve(std::string *err) {
    if (!id_.empty())
        return true;

    if (const char *env = InstanceIdEnvRaw()) {
        if (*env)
            id_ = env;
    }
    if (id_.empty())
        id_ = ReadGatewayCnfInstanceId();

    if (id_.empty()) {
        if (FormalModeEnabled()) {
            if (err)
                *err = "gateway_instance_id empty (set LUNASERVER_INSTANCE_ID or gateway.cnf)";
            return false;
        }
        id_ = "gw-0";
        LOG_WARN << "GatewayIdentity: defaulting to gw-0 (non-FORMAL); set LUNASERVER_INSTANCE_ID";
    }

    if (LooksLikeListenDerived(id_)) {
        if (err)
            *err = "gateway_instance_id must not be listen-derived (got " + id_ + ")";
        id_.clear();
        return false;
    }
    if (id_.find("0.0.0.0") != std::string::npos) {
        if (err)
            *err = "gateway_instance_id must not contain 0.0.0.0";
        id_.clear();
        return false;
    }

    LOG_INFO << "GatewayIdentity id=" << id_;
    return true;
}

/**
 * 通过嵌入式 Lua 脚本（`kLuaClaim`，原子 SET NX EX）在 Redis 中抢占当前 `gateway_instance_id`。
 * - 防止两个 Gateway 实例误配相同 ID，导致 PushBatch 定向投递与在线会话归属错乱；
 * - Redis 未就绪时记录告警并跳过；获取连接或脚本执行失败时，FORMAL 模式 fail-closed，开发模式放行；
 * - 若键已被其他实例占用（`reply[0] != "1"`），无论何种模式均返回 false。
 */
bool GatewayIdentity::ClaimOrFail(std::string *err) {
    if (id_.empty()) {
        if (err)
            *err = "gateway_instance_id not resolved";
        return false;
    }
    if (!RedisPool::Instance().ready()) {
        LOG_WARN << "GatewayIdentity: Redis unavailable; skip duplicate claim for " << id_;
        return true;
    }
    const std::string key = ClaimKey();
    auto lease = RedisPool::Instance().Acquire();
    if (!lease) {
        if (FormalModeEnabled()) {
            if (err)
                *err = "Redis lease failed for gateway claim";
            return false;
        }
        return true;
    }
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaClaim, {key}, {id_, std::to_string(kClaimTtlSec)}, &reply) ||
        reply.empty()) {
        if (err)
            *err = "gateway claim Redis error";
        return !FormalModeEnabled();
    }
    if (reply[0] != "1") {
        if (err)
            *err = "duplicate gateway_instance_id already claimed: " + id_;
        return false;
    }
    LOG_INFO << "GatewayIdentity claimed " << key << " ttl_sec=" << kClaimTtlSec;
    return true;
}

/**
 * 通过嵌入式 Lua 脚本（`kLuaRenew`）校验所有权并续约 `gw_claim` TTL。
 * 仅当键当前值仍等于本实例 `id_` 时才刷新过期时间，避免租约过期后误覆写其他实例的占领记录。
 */
bool GatewayIdentity::RenewClaim() {
    if (id_.empty())
        return false;
    if (!RedisPool::Instance().ready())
        return false;
    const std::string key = ClaimKey();
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return false;
    // 刷新 TTL；仅当 value 仍是本实例时续租，避免覆盖他人 claim。
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaRenew, {key}, {id_, std::to_string(kClaimTtlSec)}, &reply) ||
        reply.empty() || reply[0] != "1") {
        LOG_WARN << "GatewayIdentity renew failed key=" << key
                 << " reason=" << (reply.size() > 1 ? reply[1] : "err");
        return false;
    }
    return true;
}
