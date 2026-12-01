#pragma once

/**
 * @file MapLineTypes.h
 * @brief 分线/副本列表轻量类型（供 PlacementStore 与 MapLineView 共用）
 *
 * 从 PlacementStore.h 抽出，避免 MapLineView 为 MapLineInfo 拉入整份 PlacementStore。
 */

#include <cstdint>
#include <string>

struct MapLineInfo {
    uint32_t line_no = 0;
    uint64_t map_instance_id = 0;
    uint32_t occupancy = 0;
    uint32_t soft_cap = 0;
    uint32_t hard_cap = 0;
    std::string state;
    std::string owner_logic_server_id;
};

struct MapDungeonInfo {
    uint64_t map_instance_id = 0;
    uint64_t map_template_id = 0;
    uint32_t occupancy = 0;
    uint32_t members_n = 0;
    uint32_t soft_cap = 0;
    uint32_t hard_cap = 0;
    std::string state;
    std::string owner_logic_server_id;
};
