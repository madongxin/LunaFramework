#pragma once

#include "game.pb.h"

#include <cstddef>
#include <cstdint>

// 检查实际响应大小，包含长度前缀和线上头估算。单实体无法再拆，保留原有发送机会。
// 只裁剪尾部；被裁掉的实体仍在账本中，不记为写入或停放失败。
inline int FitMoveFrame(game::GameResponse &frame, int wire_limit, int header_bytes) {
    auto *events = frame.mutable_aoi_delta()->mutable_events();
    if (wire_limit >= 0) {
        const size_t overhead = sizeof(uint32_t) + header_bytes;
        while (events->size() > 1 &&
               frame.ByteSizeLong() + overhead > static_cast<size_t>(wire_limit)) {
            events->RemoveLast();
        }
    }
    return events->size();
}
