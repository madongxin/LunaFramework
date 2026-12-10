/**
 * @file SessionStoreRoute.cpp
 * @brief SessionStore 会话回滚与权威路由读写：RestorePreviousSession / UpdatePlayerRoute / GetPlayerRoute。
 *
 * 所有写路径均通过 fence_token 做 Redis Lua CAS，防止过期的连接或陈旧 RPC 覆盖最新路由。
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

/** 将十进制字符串宽松解析为 uint64_t。 */
uint64_t ParseU64(const std::string &s) {
    return static_cast<uint64_t>(std::strtoull(s.c_str(), nullptr, 10));
}

using namespace session_store_lua;

}  // namespace

/**
 * @brief 登录 BindPlayer 失败补偿：CAS 恢复被本次 AcquireSession 顶掉的旧会话。
 *
 * kLuaRestorePrevious 仅在 Redis 当前 token 仍等于 current_fence 时才生效：
 * - 若 previous.previous_fence_token 非空，则恢复旧会话全部字段并重置 TTL；
 * - 若为空，则删除本次半成品会话；
 * - 成功后若携带 operation_id，则调用 InvalidateOperation 清除 DONE 缓存，允许客户端重试。
 */
bool SessionStore::RestorePreviousSession(uint64_t player_id, const std::string &current_fence,
                                          const AcquireSessionResult &previous,
                                          const std::string &operation_id, std::string *err) {
    if (!available_ || player_id == 0 || current_fence.empty()) {
        if (err)
            *err = "invalid restore args";
        return false;
    }
    auto lease = RedisPool::Instance().Acquire();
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

/**
 * @brief 更新玩家权威路由（同 Logic 进图/换图或路由刷新，fence CAS 保护）。
 *
 * 当传入 route_version == 0 时，Lua 脚本自动按当前 routeVersion + 1 单调递增；
 * 成功后通过 route_version_out 返回最新权威 route_version。
 */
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
    auto lease = RedisPool::Instance().Acquire();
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

/**
 * @brief 带 fence 校验读取玩家权威路由快照，以及迁移附加字段（routeState / transferId）。
 *
 * 若调用方传入非空 fence_token 且与当前会话不匹配，则直接拒绝，防止陈旧连接读取新路由。
 */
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
    // 补充读取 SessionRecord 未包含的迁移态字段 routeState 与 transferId。
    auto lease = RedisPool::Instance().Acquire();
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

