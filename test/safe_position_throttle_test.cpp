#include "SafePositionThrottle.h"

int main() {
    SafePositionThrottle gate;
    if (!gate.Reserve(100, 5000, 2000, false) || gate.Reserve(9000, 5000, 2000, true))
        return 1;
    const auto sent = gate.revision++;
    if (gate.CanClear(sent) || !gate.CanClear(gate.revision))
        return 2;
    gate.queued = false;
    if (gate.Reserve(2099, 5000, 2000, true) || !gate.Reserve(2100, 5000, 2000, true))
        return 3;
    gate.queued = false;
    if (gate.Reserve(7099, 5000, 2000, false) || !gate.Reserve(7100, 5000, 2000, false))
        return 4;
    gate.Reject();
    if (!gate.Reserve(7101, 5000, 2000, false))
        return 5;
    gate.queued = false;
    if (!gate.Reserve(7102, 5000, 0, true))
        return 6;
    // P1-04: 验证相对上次落库坐标的静止跳过、切图必标脏与累计距离计算
    float dist = 0.0f;
    if (!SafePositionThrottle::HasChangedSincePersist(false, 0, 0, 0, 0, 1002, 10, 0, 10, 0.05f, &dist))
        return 7;
    if (SafePositionThrottle::HasChangedSincePersist(true, 1002, 10.0f, 0.0f, 10.0f, 1002,
                                                     10.02f, 0.0f, 10.01f, 0.05f, &dist))
        return 8;
    if (!SafePositionThrottle::HasChangedSincePersist(true, 1002, 10.0f, 0.0f, 10.0f, 1003,
                                                      10.0f, 0.0f, 10.0f, 0.05f, &dist))
        return 9;
    if (!SafePositionThrottle::HasChangedSincePersist(true, 1002, 10.0f, 0.0f, 10.0f, 1002,
                                                      14.5f, 0.0f, 10.0f, 0.05f, &dist) ||
        dist < 4.0f)
        return 10;
    return 0;
}
