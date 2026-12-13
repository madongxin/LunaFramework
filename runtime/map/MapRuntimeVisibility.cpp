/**
 * @file MapRuntimeVisibility.cpp
 * @brief MapRuntime：格子索引、邻域遍历和可见集合计算
 */

#include "MapRuntime.h"
#include "MapStaticData.h"
#include "AoiFanoutV2.h"
#include "AoiMembership.h"
#include "MoveSendConfig.h"
#include "ServerStats.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <unordered_set>
#include <vector>

uint64_t MapRuntime::CellKey(int cx, int cz) {
    return (static_cast<uint64_t>(static_cast<uint32_t>(cx)) << 32) | static_cast<uint32_t>(cz);
}

void MapRuntime::PlaceInCell(InstanceState *st, const MapEntity &e) {
    if (!st || !st->data)
        return;
    int cx = 0, cz = 0;
    st->data->WorldToAoiCell(e.PresentedX(), e.PresentedZ(), &cx, &cz);
    auto &cell = st->cells[CellKey(cx, cz)];
    if (cell.insert(e.player_id).second)
        ++st->cell_epoch;
}

void MapRuntime::RemoveFromCell(InstanceState *st, const MapEntity &e) {
    if (!st || !st->data)
        return;
    int cx = 0, cz = 0;
    st->data->WorldToAoiCell(e.PresentedX(), e.PresentedZ(), &cx, &cz);
    auto it = st->cells.find(CellKey(cx, cz));
    if (it == st->cells.end())
        return;
    if (it->second.erase(e.player_id) != 0)
        ++st->cell_epoch;
    if (it->second.empty())
        st->cells.erase(it);
}

std::unordered_set<uint64_t> MapRuntime::VisibleIds(const InstanceState &st,
                                                    const MapEntity &e) const {
    const auto t0 = std::chrono::steady_clock::now();
    const size_t cap = static_cast<size_t>(st.max_visible > 0 ? st.max_visible : max_visible_);
    struct Cand {
        uint64_t id = 0;
        float d2 = 0.f;
    };
    std::vector<Cand> cands;
    if (!st.data)
        return {};
    int cx = 0, cz = 0;
    st.data->WorldToAoiCell(e.PresentedX(), e.PresentedZ(), &cx, &cz);
    const int r = ResolvedRadius(st);
    for (int dx = -r; dx <= r; ++dx) {
        for (int dz = -r; dz <= r; ++dz) {
            auto it = st.cells.find(CellKey(cx + dx, cz + dz));
            if (it == st.cells.end())
                continue;
            for (uint64_t pid : it->second) {
                if (pid == e.player_id)
                    continue;
                auto eit = st.entities.find(pid);
                if (eit == st.entities.end() || !eit->second.connected)
                    continue;
                const float ddx = eit->second.PresentedX() - e.PresentedX();
                const float ddz = eit->second.PresentedZ() - e.PresentedZ();
                cands.push_back(Cand{pid, ddx * ddx + ddz * ddz});
            }
        }
    }
    ServerStats::aoi_candidate_sum.fetch_add(cands.size(), std::memory_order_relaxed);
    ServerStats::aoi_candidate_count.fetch_add(1, std::memory_order_relaxed);
    aoi::LimitNearest(cands, cap);
    ServerStats::aoi_selected_sum.fetch_add(cands.size(), std::memory_order_relaxed);
    const auto us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    ServerStats::ObserveAoiQueryUs(static_cast<uint64_t>(us < 0 ? 0 : us));
    std::unordered_set<uint64_t> out;
    out.reserve(cands.size());
    for (const auto &c : cands)
        out.insert(c.id);
    return out;
}

std::vector<uint64_t> MapRuntime::NeighborhoodIdsRadius(const InstanceState &st, float x, float z,
                                                        int radius) const {
    std::vector<uint64_t> ids;
    if (!st.data || radius < 0)
        return ids;
    int cx = 0, cz = 0;
    st.data->WorldToAoiCell(x, z, &cx, &cz);
    for (int dz = -radius; dz <= radius; ++dz) {
        for (int dx = -radius; dx <= radius; ++dx) {
            const uint64_t key = CellKey(cx + dx, cz + dz);
            auto cit = st.cells.find(key);
            if (cit == st.cells.end())
                continue;
            for (uint64_t pid : cit->second)
                ids.push_back(pid);
        }
    }
    return ids;
}

std::vector<uint64_t> MapRuntime::NeighborhoodIds(const InstanceState &st, float x, float z) const {
    return NeighborhoodIdsRadius(st, x, z, ResolvedRadius(st));
}

bool MapRuntime::InCellRadius(const InstanceState &st, float x0, float z0, float x1, float z1,
                              int radius) const {
    if (!st.data || radius < 0)
        return false;
    int ax = 0, az = 0, bx = 0, bz = 0;
    st.data->WorldToAoiCell(x0, z0, &ax, &az);
    st.data->WorldToAoiCell(x1, z1, &bx, &bz);
    const int dx = ax > bx ? ax - bx : bx - ax;
    const int dz = az > bz ? az - bz : bz - az;
    return dx <= radius && dz <= radius;
}

// SyncVisibleSubject / SyncSubjectUnified 在 MapRuntimePresent.cpp。调用方持有实例锁。

std::unordered_set<uint64_t> MapRuntime::DesiredVisible(const InstanceState &st,
                                                        const MapEntity &viewer) const {
    const int enter_r = ResolvedRadius(st);
    const int leave_r = enter_r + std::max(0, AoiV2LeaveExtraCells());
    const int cap = AoiUnifiedCap();
    int slack = AoiV2CapSlack();
    if (slack >= cap)
        slack = cap - 1;
    std::vector<AoiCand> cands;
    auto vis = st.visible_targets.find(viewer.player_id);
    for (uint64_t id :
         NeighborhoodIdsRadius(st, viewer.PresentedX(), viewer.PresentedZ(), leave_r)) {
        if (id == viewer.player_id)
            continue;
        auto eit = st.entities.find(id);
        if (eit == st.entities.end() || !eit->second.connected)
            continue;
        AoiCand c;
        c.id = id;
        const float dx = eit->second.PresentedX() - viewer.PresentedX();
        const float dz = eit->second.PresentedZ() - viewer.PresentedZ();
        c.d2 = dx * dx + dz * dz;
        c.in_leave = true;
        c.in_enter = InCellRadius(st, viewer.PresentedX(), viewer.PresentedZ(),
                                  eit->second.PresentedX(), eit->second.PresentedZ(), enter_r);
        c.in_notified = vis != st.visible_targets.end() && vis->second.count(id) != 0;
        cands.push_back(c);
    }
    const auto ids = SelectVisible(cands, cap, slack);
    return std::unordered_set<uint64_t>(ids.begin(), ids.end());
}
