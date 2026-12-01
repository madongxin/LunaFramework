/**
 * @file AoiEgressBudget.cpp
 * @brief 每网关出口预算字节/秒。从 AoiMoveCoalesceLedger.h 原样搬出函数体。
 */

#include "AoiEgressBudget.h"
#include "AoiMoveCoalesceLedger.h"

int AoiMoveCoalesceLedger::EgressBudgetBytesPerSec() {
        int cached = Cache().load(std::memory_order_relaxed);
        if (cached > 0)
            return cached;
        const int instances = EgressGatewayInstances();
        int v = 0;
        const int shared_kbit = EgressSharedClassKbit();
        if (shared_kbit > 0) {
            // 共用类 ceil（kbit）× 余量 ÷ 实例数 → 每网关字节/秒（线上口径）。
            const double bytes = static_cast<double>(shared_kbit) * 1000.0 / 8.0 *
                                 static_cast<double>(EgressHeadroomPercent()) / 100.0 /
                                 static_cast<double>(instances);
            v = static_cast<int>(bytes);
        } else {
            double mbps = EgressBudgetMbpsFromEnv();
            v = static_cast<int>(mbps * 1000000.0 / 8.0);
            v /= instances;
        }
        if (v < 1)
            v = 1;
        ServerStats::egress_budget_bytes_per_sec.store(v, std::memory_order_relaxed);
        Cache().store(v, std::memory_order_relaxed);
        return v;
}

int AoiMoveCoalesceLedger::LegacyBudgetBytesPerSecWholeHost() {
        double mbps = EgressBudgetMbpsFromEnv();
        int v = static_cast<int>(mbps * 1000000.0 / 8.0);
        if (v < 1)
            v = 1;
        return v;
}
