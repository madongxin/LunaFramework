/**
 * @file SessionStoreKick.cpp
 * @brief SessionStore 强制踢人（Kick）与跨 GameLogic 切线/迁移两阶段事务（Begin / Commit / Abort Transfer）。
 *
 * 所有状态变更均由 Redis Lua 原子脚本执行，通过 fence_token、generation 与 route_version
 * 防止陈旧连接或半迁移状态覆盖权威路由。
 */

#include "SessionStoreKick.h"

#include "SessionStore.h"
#include "SessionStoreLua.h"

#include "Logging.h"
#include "RedisPool.h"
#include "SecureRandom.h"
#include "ServerStats.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

/** 返回当前 Unix 秒级时间戳。 */
int64_t NowUnixSec() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

/** 生成长度为 n 字节的加密安全随机十六进制串（用于轮换 fence_token）。 */
std::string GenHex(size_t n) {
    std::string s;
    if (!SecureRandom::Hex(n, &s))
        return {};
    return s;
}

using namespace session_store_lua;

/** 将十进制字符串宽松解析为 uint64_t。 */
uint64_t ParseU64(const std::string &s) {
    return static_cast<uint64_t>(std::strtoull(s.c_str(), nullptr, 10));
}

}  // namespace

/** 简版踢人接口：仅返回成功与否及错误描述，忽略旧连接详情。 */
bool SessionStore::Kick(uint64_t player_id, const std::string &reason, std::string *err) {
    KickResult r;
    const bool ok = Kick(player_id, reason, &r);
    if (err && !ok)
        *err = r.message.empty() ? r.error_code : r.message;
    return ok;
}

/**
 * @brief 强制踢人 / 使旧会话失效。
 *
 * 通过 kLuaKick 原子轮换 fence_token 并抬升 generation，同时返回旧的 gateway_id / session_id /
 * generation（供调用方异步向旧 Gateway 发起 KickConnection）；成功后提前释放 lease 并移出在线集。
 */
bool SessionStore::Kick(uint64_t player_id, const std::string &reason, KickResult *out) {
    KickResult local;
    KickResult *r = out ? out : &local;
    *r = KickResult{};
    if (!available_ || player_id == 0) {
        r->error_code = "unavailable";
        r->message = "unavailable";
        return false;
    }
    const std::string neu = GenHex(32);
    if (neu.empty()) {
        r->error_code = "RNG_FAILED";
        r->message = "RNG_FAILED";
        return false;
    }
    auto lease = RedisPool::Instance().Acquire();
    if (!lease) {
        r->error_code = "POOL_EXHAUSTED";
        r->message = "POOL_EXHAUSTED";
        return false;
    }
    std::vector<std::string> keys{SessionKey(player_id)};
    std::vector<std::string> args{neu, std::to_string(default_ttl_sec_)};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaKick, keys, args, &reply) || reply.size() < 2) {
        r->error_code = "LUA_FAILED";
        r->message = "LUA_FAILED";
        return false;
    }
    if (reply[0] != "1") {
        r->error_code = reply.size() > 1 ? reply[1] : "KICK_FAILED";
        r->message = reply.size() > 2 ? reply[2] : r->error_code;
        return false;
    }
    r->ok = true;
    r->message = "kicked";
    if (reply.size() > 2)
        r->new_generation = static_cast<uint64_t>(std::strtoull(reply[2].c_str(), nullptr, 10));
    if (reply.size() > 3)
        r->old_gateway_id = reply[3];
    if (reply.size() > 4)
        r->old_token = reply[4];
    if (reply.size() > 5)
        r->old_session_id = reply[5];
    if (reply.size() > 6)
        r->old_generation = static_cast<uint64_t>(std::strtoull(reply[6].c_str(), nullptr, 10));
    else if (r->new_generation > 0)
        r->old_generation = r->new_generation - 1;
    LOG_INFO << "SessionStore: Kick player_id=" << player_id << " reason=" << reason
             << " generation=" << r->new_generation << " old_gw=" << r->old_gateway_id;
    // 先释放当前 Redis 连接租约再调 UntrackOnline，避免嵌套借池。
    lease = RedisPool::Lease();
    UntrackOnline(player_id);
    return true;
}

/**
 * @brief 跨 Logic 切线/迁移第一步：CAS 校验 fence_token 与 expected_route_version 后进入 TRANSFERRING 态。
 *
 * 同时在 transfer:deadlines ZSET 中写入截止时间（Now + kTransferTtlSec），
 * 若迁移中途崩溃未 Commit/Abort，将由 ExpireDueTransfers 定时自动中止回滚。
 */
bool SessionStore::BeginPlayerTransfer(const TransferBeginIn &in, TransferBeginOut *out) {
    if (!out)
        return false;
    *out = TransferBeginOut{};
    if (!available_ || in.player_id == 0 || in.fence_token.empty() || in.to_logic.empty()) {
        out->message = "invalid arg";
        out->error_code = "INVALID_ARG";
        return false;
    }
    auto lease = RedisPool::Instance().Acquire();
    if (!lease) {
        out->message = "pool exhausted";
        out->error_code = "POOL";
        return false;
    }
    std::vector<std::string> keys{SessionKey(in.player_id), TransferDeadlineKey()};
    std::vector<std::string> args{in.fence_token,
                                  std::to_string(in.expected_route_version),
                                  in.from_logic,
                                  in.to_logic,
                                  std::to_string(in.map_instance_id),
                                  std::to_string(in.map_owner_epoch),
                                  in.transfer_id,
                                  in.gateway_instance_id,
                                  std::to_string(NowUnixSec()),
                                  std::to_string(kTransferTtlSec),
                                  std::to_string(in.player_id)};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaBeginPlayerTransfer, keys, args, &reply) || reply.size() < 2) {
        ServerStats::redis_lua_errors.fetch_add(1, std::memory_order_relaxed);
        out->message = "lua failed";
        out->error_code = "LUA";
        return false;
    }
    out->error_code = reply[1];
    if (reply[0] != "1") {
        out->message = reply.size() > 2 ? reply[2] : reply[1];
        return false;
    }
    out->ok = true;
    out->transfer_id = reply.size() > 2 ? reply[2] : in.transfer_id;
    out->route_version = reply.size() > 3 ? ParseU64(reply[3]) : 0;
    out->route_state = reply.size() > 4 ? reply[4] : "TRANSFERRING";
    out->message = "ok";
    return true;
}

/**
 * @brief 跨 Logic 切线/迁移提交：校验 fence_token 与 transfer_id 一致后，将权威路由切到目标 Logic/Map。
 *
 * 提交后单调抬升 route_version、恢复 routeState=ONLINE，并从 transfer:deadlines 移除超时记录。
 */
bool SessionStore::CommitPlayerTransfer(const TransferCommitIn &in, TransferCommitOut *out) {
    if (!out)
        return false;
    *out = TransferCommitOut{};
    if (!available_ || in.player_id == 0 || in.fence_token.empty() || in.transfer_id.empty() ||
        in.to_logic.empty()) {
        out->message = "invalid arg";
        out->error_code = "INVALID_ARG";
        return false;
    }
    auto lease = RedisPool::Instance().Acquire();
    if (!lease) {
        out->message = "pool exhausted";
        out->error_code = "POOL";
        return false;
    }
    std::vector<std::string> keys{SessionKey(in.player_id), TransferDeadlineKey()};
    std::vector<std::string> args{in.fence_token,
                                  in.transfer_id,
                                  in.to_logic,
                                  std::to_string(in.map_instance_id),
                                  std::to_string(in.map_owner_epoch),
                                  in.gateway_instance_id,
                                  std::to_string(in.player_id)};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaCommitPlayerTransfer, keys, args, &reply) || reply.size() < 2) {
        out->message = "lua failed";
        out->error_code = "LUA";
        return false;
    }
    out->error_code = reply[1];
    if (reply[0] != "1") {
        out->message = reply.size() > 2 ? reply[2] : reply[1];
        return false;
    }
    out->ok = true;
    out->route_version = reply.size() > 2 ? ParseU64(reply[2]) : 0;
    out->gamelogic_instance_id = reply.size() > 3 ? reply[3] : in.to_logic;
    out->map_instance_id = reply.size() > 4 ? ParseU64(reply[4]) : in.map_instance_id;
    out->map_owner_epoch = reply.size() > 5 ? ParseU64(reply[5]) : in.map_owner_epoch;
    out->route_state = reply.size() > 6 ? reply[6] : "ONLINE";
    out->message = "ok";
    return true;
}

/**
 * @brief 跨 Logic 切线/迁移中止回滚：校验 fence_token 与 transfer_id 后恢复迁移前 ONLINE 路由。
 *
 * 同时清理 transfer:deadlines 索引，并通过 route_version_out 带回回滚后的权威版本号。
 */
bool SessionStore::AbortPlayerTransfer(uint64_t player_id, const std::string &fence_token,
                                       const std::string &transfer_id, std::string *err,
                                       uint64_t *route_version_out) {
    if (!available_ || player_id == 0 || fence_token.empty()) {
        if (err)
            *err = "invalid arg";
        return false;
    }
    auto lease = RedisPool::Instance().Acquire();
    if (!lease) {
        if (err)
            *err = "pool exhausted";
        return false;
    }
    std::vector<std::string> keys{SessionKey(player_id), TransferDeadlineKey()};
    std::vector<std::string> args{fence_token, transfer_id, std::to_string(player_id)};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaAbortPlayerTransfer, keys, args, &reply) || reply.size() < 2) {
        if (err)
            *err = "lua failed";
        return false;
    }
    if (reply[0] != "1") {
        if (err)
            *err = reply.size() > 2 ? reply[2] : reply[1];
        return false;
    }
    if (route_version_out && reply.size() > 2)
        *route_version_out = ParseU64(reply[2]);
    return true;
}

