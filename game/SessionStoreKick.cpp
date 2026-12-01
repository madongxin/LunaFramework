/**
 * @file SessionStoreKick.cpp
 * @brief 顶号，以及切线的 Begin / Commit / Abort。
 * 从 SessionStore.cpp 原样搬迁，不改函数体。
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

int64_t NowUnixSec() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

std::string GenHex(size_t n) {
    std::string s;
    if (!SecureRandom::Hex(n, &s))
        return {};
    return s;
}

using namespace session_store_lua;

uint64_t ParseU64(const std::string &s) {
    return static_cast<uint64_t>(std::strtoull(s.c_str(), nullptr, 10));
}

}  // namespace

bool SessionStore::Kick(uint64_t player_id, const std::string &reason, std::string *err) {
    KickResult r;
    const bool ok = Kick(player_id, reason, &r);
    if (err && !ok)
        *err = r.message.empty() ? r.error_code : r.message;
    return ok;
}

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
    IRedisPool &redis_pool_4 = RedisPool::Instance();
    auto lease = redis_pool_4.Acquire();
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
    lease = RedisPool::Lease();
    UntrackOnline(player_id);
    return true;
}

bool SessionStore::BeginPlayerTransfer(const TransferBeginIn &in, TransferBeginOut *out) {
    if (!out)
        return false;
    *out = TransferBeginOut{};
    if (!available_ || in.player_id == 0 || in.fence_token.empty() || in.to_logic.empty()) {
        out->message = "invalid arg";
        out->error_code = "INVALID_ARG";
        return false;
    }
    IRedisPool &redis_pool_3 = RedisPool::Instance();
    auto lease = redis_pool_3.Acquire();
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
    IRedisPool &redis_pool_2 = RedisPool::Instance();
    auto lease = redis_pool_2.Acquire();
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

bool SessionStore::AbortPlayerTransfer(uint64_t player_id, const std::string &fence_token,
                                       const std::string &transfer_id, std::string *err,
                                       uint64_t *route_version_out) {
    if (!available_ || player_id == 0 || fence_token.empty()) {
        if (err)
            *err = "invalid arg";
        return false;
    }
    IRedisPool &redis_pool_1 = RedisPool::Instance();
    auto lease = redis_pool_1.Acquire();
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

