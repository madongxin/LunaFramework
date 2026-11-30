/**
 * @file MapRuntimeInternal.cpp
 * @brief MapRuntime 共享辅助函数实现（原 MapRuntime.cpp 匿名命名空间原样搬迁）
 */

#include "MapRuntimeInternal.h"

#include "Logging.h"
#include "MoveSendConfig.h"
#include "OpsMetrics.h"
#include "ServerStats.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <vector>

namespace map_runtime_internal {

void CountAoiLeave(AoiLeaveReason reason, bool unexpected) {
    const int idx = static_cast<int>(reason);
    if (idx >= 0 && idx < static_cast<int>(AoiLeaveReason::Count))
        ServerStats::aoi_leave_by_reason[idx].fetch_add(1, std::memory_order_relaxed);
    if (unexpected)
        ServerStats::aoi_unexpected_leave.fetch_add(1, std::memory_order_relaxed);
}

int LeaveCells(const MapStaticData *data, float x0, float z0, float x1, float z1) {
    if (!data)
        return -1;
    int ax = 0, az = 0, bx = 0, bz = 0;
    data->WorldToAoiCell(x0, z0, &ax, &az);
    data->WorldToAoiCell(x1, z1, &bx, &bz);
    const int dx = ax > bx ? ax - bx : bx - ax;
    const int dz = az > bz ? az - bz : bz - az;
    return dx > dz ? dx : dz;
}

bool Finite4(float a, float b, float c, float d) {
    return std::isfinite(a) && std::isfinite(b) && std::isfinite(c) && std::isfinite(d);
}

void LogMoveTrace(const char *step, const MapEntity &e, float from_x, float from_z, float dist,
                  float dt, int watchers, bool glide, bool route, bool clamped) {
    // 正式压测默认关：开启时 logic 日志可达数十 MB/小时，淹没真实 WARN。
    if (!MoveTraceEnabled())
        return;
    const float speed = e.move_speed > 0.f ? e.move_speed : 10.f;
    char nums[192];
    std::snprintf(nums, sizeof(nums),
                  "from=%.1f,%.1f to=%.1f,%.1f presented=%.1f,%.1f dist=%.1f dt=%.3f speed=%.1f",
                  from_x, from_z, e.x, e.z, e.PresentedX(), e.PresentedZ(), dist, dt, speed);
    LOG_INFO << "move-trace step=" << step << " player_id=" << e.player_id
             << " name=" << e.player_name << " state_seq=" << e.state_seq
             << " client_seq=" << e.last_client_seq << " " << nums << " glide=" << (glide ? 1 : 0)
             << " route=" << (route ? 1 : 0) << " clamp=" << (clamped ? 1 : 0)
             << " watchers=" << watchers;
}

int64_t MapEntityCountForMetrics() { return MapRuntime::Instance().TotalEntityCount(); }

std::mutex g_rate_mu;
std::vector<int64_t> g_move_intervals_ms;

void NoteMoveInterval(int64_t delta_ms) {
    if (delta_ms <= 0)
        return;
    std::lock_guard<std::mutex> lk(g_rate_mu);
    if (g_move_intervals_ms.size() >= 512)
        g_move_intervals_ms.erase(g_move_intervals_ms.begin());
    g_move_intervals_ms.push_back(delta_ms);
}

void SampleAoiMotion(int64_t *moving, int64_t *stationary, std::vector<int64_t> *intervals_ms) {
    if (moving)
        *moving = 0;
    if (stationary)
        *stationary = 0;
    MapRuntime::Instance().CopyMotionCounts(moving, stationary);
    if (!intervals_ms)
        return;
    std::lock_guard<std::mutex> lk(g_rate_mu);
    *intervals_ms = g_move_intervals_ms;
}

int64_t PercentileOf(std::vector<int64_t> values, double q) {
    if (values.empty())
        return -1;
    std::sort(values.begin(), values.end());
    size_t i = static_cast<size_t>(q * static_cast<double>(values.size() - 1));
    if (i >= values.size())
        i = values.size() - 1;
    return values[i];
}

int64_t LeaveRetryGapMs(int tries_sent) {
    if (tries_sent <= 1)
        return 1000;
    if (tries_sent == 2)
        return 2000;
    if (tries_sent == 3)
        return 4000;
    return 5000;
}

int64_t ViewerLeaveBackoffMs(int streak) {
    int64_t gap = 1000;
    const int n = streak < 1 ? 1 : streak;
    for (int i = 1; i < n; ++i) {
        if (gap >= 30000)
            return 30000;
        gap *= 2;
    }
    if (gap > 30000)
        gap = 30000;
    return gap;
}

int64_t EnterRetryGapMs(int tries_sent) {
    if (tries_sent <= 1)
        return 200;
    if (tries_sent == 2)
        return 1000;
    if (tries_sent == 3)
        return 2000;
    return 5000;
}

}  // namespace map_runtime_internal
