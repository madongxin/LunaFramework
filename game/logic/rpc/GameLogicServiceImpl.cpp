/**
 * @file GameLogicServiceImpl.cpp
 * @brief 共享玩家绑定状态、节点与会话校验，以及定向推送所需的绑定查询。
 */
#include "GameLogicServiceImpl.h"
#include "GameLogicServiceInternal.h"

#include "MapInstanceRegistry.h"

namespace game_logic_service_internal {

std::mutex g_bound_mu;
std::unordered_map<uint64_t, BoundPlayer> g_bound;

bool LocalLogicOk(const std::string &req_logic, std::string *err) {
    if (req_logic.empty())
        return true;  // 兼容旧客户端未填
    const std::string &local = MapInstanceRegistry::Instance().local_instance_id();
    if (req_logic == local)
        return true;
    if (err)
        *err = "wrong gamelogic owner want=" + local + " got=" + req_logic;
    return false;
}

bool FenceOk(uint64_t player_id, const std::string &session_id, const std::string &fence,
             uint64_t generation, std::string *err) {
    std::lock_guard<std::mutex> lk(g_bound_mu);
    auto it = g_bound.find(player_id);
    if (it == g_bound.end()) {
        if (err)
            *err = "player not bound";
        return false;
    }
    if (!session_id.empty() && it->second.session_id != session_id) {
        if (err)
            *err = "session_id mismatch";
        return false;
    }
    if (it->second.fence_token != fence) {
        if (err)
            *err = "fence_token rejected";
        return false;
    }
    if (generation != 0 && it->second.generation != 0 && generation != it->second.generation) {
        if (err)
            *err = "generation rejected";
        return false;
    }
    return true;
}

}  // namespace game_logic_service_internal

using game_logic_service_internal::g_bound;
using game_logic_service_internal::g_bound_mu;

namespace {

bool GetPushTargetLocked(uint64_t player_id, std::string *gateway_instance_id,
                         std::string *session_id) {
    auto it = g_bound.find(player_id);
    if (it == g_bound.end())
        return false;
    if (gateway_instance_id)
        *gateway_instance_id = it->second.gateway_instance_id;
    if (session_id)
        *session_id = it->second.session_id;
    return !it->second.gateway_instance_id.empty() && !it->second.session_id.empty();
}

}  // namespace

bool GameLogicGetPushTarget(uint64_t player_id, std::string *gateway_instance_id,
                            std::string *session_id) {
    std::lock_guard<std::mutex> lk(g_bound_mu);
    return GetPushTargetLocked(player_id, gateway_instance_id, session_id);
}

bool GameLogicGetBoundMeta(uint64_t player_id, std::string *gateway_instance_id,
                           std::string *session_id, std::string *fence_token,
                           uint64_t *generation) {
    std::lock_guard<std::mutex> lk(g_bound_mu);
    auto it = g_bound.find(player_id);
    if (it == g_bound.end())
        return false;
    if (gateway_instance_id)
        *gateway_instance_id = it->second.gateway_instance_id;
    if (session_id)
        *session_id = it->second.session_id;
    if (fence_token)
        *fence_token = it->second.fence_token;
    if (generation)
        *generation = it->second.generation;
    return true;
}
