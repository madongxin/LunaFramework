#include "AoiFanoutV2.h"

AoiCand aoi::SubscriptionCandidate(uint64_t id, float dx, float dz, bool in_enter, bool notified) {
    return {id, dx * dx + dz * dz, in_enter, true, notified};
}

std::vector<uint64_t> SelectVisible(std::vector<AoiCand> cands, int cap, int slack) {
    if (cap < 1)
        cap = 1;
    if (slack < 0)
        slack = 0;
    if (slack >= cap)
        slack = cap - 1;
    std::sort(cands.begin(), cands.end(), aoi::Nearer<AoiCand>);
    std::vector<uint64_t> desired;
    std::vector<char> kept(cands.size(), 0);
    for (size_t i = 0; i < cands.size(); ++i) {
        const auto &c = cands[i];
        if (!c.in_notified || !c.in_leave)
            continue;
        const int rank = static_cast<int>(i) + 1;
        if (rank <= cap + slack) {
            kept[i] = 1;
            desired.push_back(c.id);
        }
    }
    if (static_cast<int>(desired.size()) > cap)
        desired.resize(static_cast<size_t>(cap));
    int held = static_cast<int>(desired.size());
    // 集合不足 N-slack 时按名次补到 N。已经站在这条线以上时，新来的人必须排进 N-slack。
    const bool underfilled = held < cap - slack;
    for (size_t i = 0; i < cands.size() && held < cap; ++i) {
        if (kept[i])
            continue;
        const auto &c = cands[i];
        if (!c.in_enter)
            continue;
        const int rank = static_cast<int>(i) + 1;
        if (!underfilled && rank > cap - slack)
            continue;
        desired.push_back(c.id);
        ++held;
    }
    return desired;
}
