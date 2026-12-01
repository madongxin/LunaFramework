#pragma once

/**
 * @file MapRuntimeInternal.h
 * @brief MapRuntime 各 .cpp 共享的文件内辅助函数（原 MapRuntime.cpp 匿名命名空间）。
 *
 * 不改变公开 API；仅供 MapRuntime*.cpp 使用。名字与默认行为保持原样搬迁。
 */

#include "AoiLeaveReason.h"
#include "MapRuntime.h"
#include "MapStaticData.h"

#include <cstdint>
#include <vector>

namespace map_runtime_internal {

void CountAoiLeave(AoiLeaveReason reason, bool unexpected);
int LeaveCells(const MapStaticData *data, float x0, float z0, float x1, float z1);
bool Finite4(float a, float b, float c, float d);
void LogMoveTrace(const char *step, const MapEntity &e, float from_x, float from_z, float dist,
                  float dt, int watchers, bool glide, bool route, bool clamped);

int64_t MapEntityCountForMetrics();
void NoteMoveInterval(int64_t delta_ms);
void SampleAoiMotion(int64_t *moving, int64_t *stationary, std::vector<int64_t> *intervals_ms);

int64_t PercentileOf(std::vector<int64_t> values, double q);

int64_t LeaveRetryGapMs(int tries_sent);
int64_t ViewerLeaveBackoffMs(int streak);
int64_t EnterRetryGapMs(int tries_sent);

}  // namespace map_runtime_internal
