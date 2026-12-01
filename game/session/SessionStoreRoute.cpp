/**
 * @file SessionStoreRoute.cpp
 * 恢复旧会话、更新路由、读取路由。
 * 从 SessionStore.cpp 原样搬迁，不改函数体。
 */

#include "SessionStore.h"
#include "SessionStoreLua.h"
#include "game.pb.h"

#include "Logging.h"
#include "RedisPool.h"
#include "ServerStats.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace {

int64_t NowUnixSec() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

uint64_t ParseU64(const std::string &s) {
    return static_cast<uint64_t>(std::strtoull(s.c_str(), nullptr, 10));
}

int64_t ParseI64(const std::string &s) {
    return static_cast<int64_t>(std::strtoll(s.c_str(), nullptr, 10));
}

using namespace session_store_lua;

}  // namespace

bool SessionStore::RestorePreviousSession(uint64_t player_id, const std::string &current_fence,
                                          const AcquireSessionResult &previous,
                                          const std::string &operation_id, std::string *err) {
    if (!available_ || player_id == 0 || current_fence.empty()) {
        if (err)
            *err = "invalid restore args";
        return false;
    }
    IRedisPool &redis_pool_3 = RedisPool::Instance();
    auto lease = redis_pool_3.Acquire();
    if (!lease) {
        if (err)
            *err = "POOL_EXHAUSTED";
        return false;
    }
    std::vector<std::string> keys{SessionKey(player_id)};
    std::vector<std::string> args{
        current_fence,
        previous.previous_fence_token,
        previous.previous_session_id,
        std::to_string(previous.previous_generation),
        previous.previous_gateway_instance_id,
        previous.previous_device_id,
        previous.previous_gamelogic_instance_id,
        std::to_string(previous.previous_map_instance_id),
        std::to_string(previous.previous_map_owner_epoch),
        std::to_string(previous.previous_route_version),
        std::to_string(previous.previous_server_id),
        std::to_string(previous.previous_login_time_sec),
        std::to_string(default_ttl_sec_),
    };
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaRestorePrevious, keys, args, &reply) || reply.empty()) {
        if (err)
            *err = "LUA_FAILED";
        return false;
    }
    if (reply[0] != "1") {
        if (err)
            *err = reply.size() > 1 ? reply[1] : "RESTORE_FAILED";
        return false;
    }
    if (!operation_id.empty())
        InvalidateOperation(operation_id);
    LOG_INFO << "SessionStore: RestorePrevious player_id=" << player_id
             << " result=" << (reply.size() > 1 ? reply[1] : "ok")
             << " prev_gw=" << previous.previous_gateway_instance_id;
    return true;
}

bool SessionStore::UpdatePlayerRoute(uint64_t player_id, const std::string &fence_token,
                                     const std::string &gamelogic_instance_id,
                                     uint64_t map_instance_id, uint64_t map_owner_epoch,
                                     uint64_t route_version, const std::string &gateway_instance_id,
                                     const std::string &push_endpoint, uint64_t *route_version_out,
                                     std::string *err) {
    if (!available_ || player_id == 0 || fence_token.empty()) {
        if (err)
            *err = "invalid arg";
        return false;
    }
    IRedisPool &redis_pool_2 = RedisPool::Instance();
    auto lease = redis_pool_2.Acquire();
    if (!lease) {
        if (err)
            *err = "pool exhausted";
        return false;
    }
    std::vector<std::string> keys{SessionKey(player_id)};
    std::vector<std::string> args{fence_token,
                                  gamelogic_instance_id,
                                  std::to_string(map_instance_id),
                                  std::to_string(map_owner_epoch),
                                  std::to_string(route_version),
                                  gateway_instance_id,
                                  push_endpoint};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaUpdatePlayerRoute, keys, args, &reply) || reply.size() < 2) {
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

bool SessionStore::GetPlayerRoute(uint64_t player_id, const std::string &fence_token,
                                  SessionRecord *out, std::string *route_state,
                                  std::string *transfer_id, std::string *err) {
    if (!available_ || !out) {
        if (err)
            *err = "unavailable";
        return false;
    }
    if (!LoadSession(player_id, out)) {
        if (err)
            *err = "not found";
        return false;
    }
    if (!fence_token.empty() && out->token != fence_token) {
        if (err)
            *err = "fence mismatch";
        return false;
    }
    IRedisPool &redis_pool_1 = RedisPool::Instance();
    auto lease = redis_pool_1.Acquire();
    if (lease) {
        std::map<std::string, std::string> fields;
        if (lease->HGetAll(SessionKey(player_id), &fields)) {
            if (route_state)
                *route_state = fields.count("routeState") ? fields["routeState"] : "ONLINE";
            if (transfer_id)
                *transfer_id = fields.count("transferId") ? fields["transferId"] : "";
        }
    } else if (route_state) {
        *route_state = "ONLINE";
    }
    return true;
}

