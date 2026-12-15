#pragma once

/**
 * @brief 仅供 GameLogic 服务的绑定、调度和迁移实现共享。不要在各编译单元另建绑定表。
 */
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

namespace game_logic_service_internal {

struct BoundPlayer {
    std::string session_id;
    std::string fence_token;
    std::string gateway_instance_id;
    uint64_t map_instance_id = 0;
    uint64_t map_owner_epoch = 0;
    uint64_t route_version = 0;
    uint64_t generation = 0;
    uint64_t last_client_seq = 0;
    std::string last_response_frame;
    bool frozen = false;
    std::string transfer_id;
    std::string last_import_checksum;
};

// 表与锁只在 GameLogicServiceImpl.cpp 定义。直接读写表时须持有同一把锁。
extern std::mutex g_bound_mu;
extern std::unordered_map<uint64_t, BoundPlayer> g_bound;

bool LocalLogicOk(const std::string &req_logic, std::string *err);

// 内部获取 g_bound_mu，调用方不能持锁进入。
bool FenceOk(uint64_t player_id, const std::string &session_id, const std::string &fence,
             uint64_t generation, std::string *err);

}  // namespace game_logic_service_internal
