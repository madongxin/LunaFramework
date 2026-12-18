#include "AoiFanoutV2.h"
#include "AoiMovePolicy.h"

#include <cstdio>

int main() {
    // 强制模式扣除控制帧后仍保留移动下限，已发字节不能重复使用。
    if (aoi::RemainingMoveBytes(900, 120, 850, 1000, 20, true) != 80 ||
        aoi::RemainingMoveBytes(900, 220, 850, 1000, 20, true) != 0 ||
        aoi::RemainingMoveBytes(900, 120, 850, 1000, 20, false) != 780)
        return 1;
    if (aoi::MoveEventLimit(117, 52, 4, false, 1000, 66) != 0 ||
        aoi::MoveEventLimit(118, 52, 4, false, 1000, 66) != 1 ||
        aoi::MoveEventLimit(0, 52, 4, true, 999, 66) != 0 ||
        aoi::MoveEventLimit(0, 52, 4, true, 1000, 66) != 1 ||
        aoi::MoveEventLimit(52, 52, 4, true, 1000, 66) != 4)
        return 2;

    std::vector<aoi::MoveCandidate> near{{5, 50, 1}, {3, 20}, {2, 20}, {4, 30}};
    std::vector<aoi::MoveCandidate> far{{7, 70}};
    const auto picked = aoi::PickByLayer(near, far, 4, 50);
    if (picked.size() != 4 || picked[0].id != 4 || picked[1].id != 2 ||
        picked[2].id != 3 || picked[3].id != 7)
        return 3;
    const auto legacy = aoi::PickLegacy(near, 2);
    if (legacy.size() != 2 || legacy[0].id != 5 || legacy[1].id != 4)
        return 4;
    near.clear();
    if (aoi::PickByLayer(near, far, 1, 0).size() != 1)
        return 5;

    near = {{1, 9000, 0, 1, true, 1200}};
    far = {{2, 3000, 4, 0, true, 2800}};
    const auto urgent = aoi::PickByLayer(near, far, 1, 80);
    if (urgent.size() != 1 || urgent.front().id != 2)
        return 7;
    far.front().pending_ms = 1100;
    if (aoi::PickByLayer(near, far, 1, 80).at(0).id != 1)
        return 8;

    // 原规则优先少尝试者。仅在达到 500ms 时，才把名额让给更早入槽的近层实体。
    near = {{1, 1000, 0, 1, false, 50}, {2, 700, 3, 1, false, 499}};
    far = {{3, 2000, 0, 0, false, 700}};
    if (aoi::PickByLayer(near, far, 1, 75, 500).at(0).id != 1)
        return 9;
    for (auto &c : near)
        if (c.id == 2)
            c.pending_ms = 500;
    if (aoi::PickByLayer(near, far, 1, 75).at(0).id != 1)
        return 10;
    const auto aged = aoi::PickByLayer(near, far, 2, 50, 500);
    if (aged.size() != 2 || aged[0].id != 2 || aged[1].id != 3)
        return 11;
    far[0].hard = true;
    if (aoi::PickByLayer(near, far, 1, 75, 500).at(0).id != 3)
        return 12;
    near.push_back({4, 4000, 9, 1, true, 4000});
    if (aoi::PickByLayer(near, far, 1, 75, 500).at(0).id != 4)
        return 13;

    const auto held = aoi::SubscriptionCandidate(8, -3, 4, false, true);
    const auto fresh = aoi::SubscriptionCandidate(9, 1, 1, false, false);
    if (held.d2 != 25 || SelectVisible({fresh, held}, 2, 0) != std::vector<uint64_t>{8})
        return 6;
    std::puts("aoi_move_policy_test PASS");
    return 0;
}
