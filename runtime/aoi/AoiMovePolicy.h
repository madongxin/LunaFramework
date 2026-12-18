#pragma once

#include <cstdint>
#include <vector>

namespace aoi {

// 账本负责窗口、配置和计数。这里仅计算本轮可用字节及人数，不扣减额度。
int RemainingMoveBytes(int ceiling, int used, int control, int budget, int floor_percent,
                       bool enforce);
int MoveEventLimit(int remain, int est_bytes, int max_n, bool legacy, int64_t oldest,
                   int header_bytes);

struct MoveCandidate {
    uint64_t id = 0;
    int64_t gap = 0;
    int attempts = 0;
    int layer = -1;
    bool hard = false;
    int64_t pending_ms = 0;
};

// 调用方已筛掉不满足发送间隔的对象。部分排序会改写候选顺序，名额必须为正。
std::vector<MoveCandidate> PickLegacy(std::vector<MoveCandidate> &cands, int limit);
std::vector<MoveCandidate> PickByLayer(std::vector<MoveCandidate> &near,
                                       std::vector<MoveCandidate> &far, int limit, int near_percent,
                                       int64_t near_priority_ms = 0);

}  // namespace aoi
