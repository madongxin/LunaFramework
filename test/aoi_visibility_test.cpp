#include "AoiFanoutV2.h"

#include <cstdio>

int main() {
    std::vector<AoiCand> candidates{{9, 4}, {3, 1}, {2, 4}, {5, 4}};
    aoi::LimitNearest(candidates, 4);
    if (candidates.size() != 4 || candidates[0].id != 9 || candidates[1].id != 3 ||
        candidates[2].id != 2 || candidates[3].id != 5)
        return 1;

    // 截断只保证入选集合，不要求 nth_element 对前缀排序。
    aoi::LimitNearest(candidates, 2);
    if (candidates.size() != 2 ||
        !((candidates[0].id == 3 && candidates[1].id == 2) ||
          (candidates[0].id == 2 && candidates[1].id == 3)))
        return 2;
    aoi::LimitNearest(candidates, 0);
    if (!candidates.empty())
        return 3;

    // 已通知的第 4 名仍在离开半径内，优先保留。第 5 名超出 cap + slack。
    std::vector<AoiCand> ring{{2, 1, true, true, false}, {1, 1, true, true, false},
                              {3, 2, false, true, false}, {4, 3, false, true, true},
                              {5, 4, false, true, true}};
    if (SelectVisible(ring, 3, 1) != std::vector<uint64_t>{4, 1, 2})
        return 4;
    if (SelectVisible(ring, 0, -1) != std::vector<uint64_t>{1})
        return 5;

    // 保留人数达到 cap - slack 时，排名在该线之后的新人不能补位。
    ring[0].in_notified = ring[1].in_notified = true;
    ring[2].in_enter = true;
    ring[3].in_leave = false;
    if (SelectVisible(ring, 3, 1) != std::vector<uint64_t>{1, 2})
        return 6;
    std::puts("aoi_visibility_test PASS");
    return 0;
}
