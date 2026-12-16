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
    return 0;
}
