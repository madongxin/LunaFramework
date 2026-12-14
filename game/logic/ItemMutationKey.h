#pragma once

#include "ForwardMetaContext.h"

#include <cstdint>
#include <string>

namespace item_mutation {

// 保留会话、序号和操作名的历史拼接顺序。
inline std::string RoutedKey(const char *op, uint64_t player_id, uint32_t item_id, uint32_t count,
                             const ForwardRouteMeta &meta) {
    return meta.session_id + ":" + std::to_string(meta.client_seq) + ":" + op + ":" +
           std::to_string(player_id) + ":" + std::to_string(item_id) + ":" + std::to_string(count);
}

// 本地回放仅使用非零客户端序号，空键由调用方跳过。
inline std::string LocalKey(const char *op, uint64_t player_id, uint32_t item_id, uint32_t count,
                            const ForwardRouteMeta *meta) {
    if (!meta || meta->client_seq == 0)
        return {};
    return RoutedKey(op, player_id, item_id, count, *meta);
}

// GameDB 在零序号时也使用转发信息。仅无转发信息时才拼接预期资产版本。
inline std::string GameDbKey(const char *op, uint64_t player_id, uint32_t item_id, uint32_t count,
                             uint64_t expected_version, const ForwardRouteMeta *meta) {
    std::string key = std::string("logic:") + op + ":";
    if (meta)
        return key + RoutedKey(op, player_id, item_id, count, *meta);
    return key + std::to_string(player_id) + ":" + std::to_string(item_id) + ":" +
           std::to_string(count) + ":v" + std::to_string(expected_version);
}

}  // namespace item_mutation
