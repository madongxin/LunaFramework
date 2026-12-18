#pragma once

#include <cmath>
#include <cstdint>

namespace aoi {

enum class VelocityTrigger { Start, Speed, Turn, ProtectedTurn, Candidate };

// 只分析连续移动。起停、明显变速、近处、关键帧和漂移仍由原有路径发送。
// 速度向量差限制为 0.25m/s，同时限制相对夹角，防止低速掉头被吞掉。
inline VelocityTrigger ClassifyVelocity(float x, float z, float nx, float nz,
                                        bool was_moving, bool far, bool keyframe,
                                        bool drifted, int64_t age_ms, float error_cm) {
    if (!was_moving)
        return VelocityTrigger::Start;
    const float a = std::hypot(x, z), b = std::hypot(nx, nz);
    if (!(std::fabs(a - b) <= 0.05f))
        return VelocityTrigger::Speed;
    const float dx = nx - x, dz = nz - z;
    constexpr float cos_three_degrees = 0.998629535f;
    if (!(dx * dx + dz * dz <= 0.0625f && x * nx + z * nz >= a * b * cos_three_degrees))
        return VelocityTrigger::Turn;
    if (!far || keyframe || drifted || age_ms <= 0 || age_ms >= 150 ||
        !(error_cm >= 0.f && error_cm <= 10.f))
        return VelocityTrigger::ProtectedTurn;
    return VelocityTrigger::Candidate;
}

// 外推与分层的距离边界不同。即使外推已判定为远距，也不能压掉近层的更新。
inline bool DeferFarTurn(VelocityTrigger trigger, float distance2, float near_m, bool enabled) {
    return enabled && trigger == VelocityTrigger::Candidate && std::isfinite(distance2) &&
           distance2 > near_m * near_m;
}

}  // namespace aoi
