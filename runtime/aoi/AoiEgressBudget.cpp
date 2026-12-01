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

int AoiMoveCoalesceLedger::DecideMoveBudgetLimit(int64_t now, int per_conn_budget, int est_bytes,
                                                 int &max_n, int64_t *wait_ms, int64_t oldest,
                                                 bool *any_hard_out) {
        if (budget_window_ms_ == 0 || now - budget_window_ms_ >= 1000) {
            budget_window_ms_ = now;
            budget_bytes_ = 0;
            control_bytes_ = 0;
            over_reported_ = 0;
        }
        window_budget_ = per_conn_budget > 0 ? per_conn_budget : 16 * 1024;
        int budget = per_conn_budget > 0 ? per_conn_budget : 16 * 1024;
        if (quota_numerator_ > 0 && quota_numerator_ < 100)
            max_n = std::max(1, max_n * quota_numerator_ / 100);
        bool any_hard = false;
        if (!legacy_) {
            for (const auto &kv : entities_) {
                if (kv.second.in_flight || kv.second.pending_since_ms <= 0)
                    continue;
                const int64_t age = now - kv.second.pending_since_ms;
                const int cap = kv.second.layer == 1 ? NearHardSilenceMs() : FarHardSilenceMs();
                if (age >= cap)
                    any_hard = true;
            }
        }
        int ceiling = budget;
        if (enforce_budget_) {
            // 重传预留：整份额度先乘 (100-reserve)%。硬静默只告警，不突破这份额度。
            const int reserve = EgressRetransReservePercent();
            ceiling = budget * (100 - reserve) / 100;
            if (ceiling < 1)
                ceiling = 1;
            if (any_hard)
                ServerStats::egress_hard_silence_warn.fetch_add(1, std::memory_order_relaxed);
        } else {
            const int normal_budget = budget * (100 - kBudgetReservePercent) / 100;
            ceiling = any_hard ? budget : normal_budget;
        }
        int remain = ceiling - budget_bytes_;
        if (enforce_budget_) {
            // 控制帧占用同窗口；位置额度不低于 floor%。
            const int floor = budget * EgressMoveFloorPercent() / 100;
            int after_control = ceiling - control_bytes_ - budget_bytes_;
            if (after_control < floor - budget_bytes_)
                after_control = floor - budget_bytes_;
            if (after_control < 0)
                after_control = 0;
            remain = after_control;
        }
        if (remain < 0)
            remain = 0;
        int limit = 0;
        if (legacy_) {
            const bool force = oldest >= 1000;
            if (force)
                limit = remain >= est_bytes ? max_n : 1;
            else if (remain >= est_bytes)
                limit = std::min(max_n, remain / est_bytes);
            if (force && remain < est_bytes)
                limit = std::max(limit, 1);
        } else if (remain >= est_bytes + kOnWireHeaderBytes) {
            limit = (remain - kOnWireHeaderBytes) / est_bytes;
            if (limit > max_n)
                limit = max_n;
        }
        // 字节预算不够时也不能把已经走出约 200ms 的人留在槽里。客户端只播收到的坐标，
        // 隔几秒才收到一个点就会停住，再一下子出现在几十米外。
        // EGRESS_ENFORCE / 分层强制时不抬人数，字节配额是硬上限，静默可以变长。
        if (!legacy_ && !enforce_budget_) {
            int due = 0;
            for (const auto &kv : entities_) {
                if (kv.second.in_flight || kv.second.pending_since_ms <= 0)
                    continue;
                const int64_t gap =
                    kv.second.last_written_ms <= 0 ? 1000000 : now - kv.second.last_written_ms;
                if (gap >= 200)
                    ++due;
            }
            if (due > limit)
                limit = due < max_n ? due : max_n;
        }
        if (limit <= 0) {
            if (wait_ms) {
                *wait_ms = 1000 - (now - budget_window_ms_);
                if (*wait_ms < 50)
                    *wait_ms = 50;
            }
            ServerStats::aoi_move_budget_defer.fetch_add(1, std::memory_order_relaxed);
            if (enforce_budget_)
                ServerStats::egress_budget_exhausted.fetch_add(1, std::memory_order_relaxed);
        }
        if (any_hard_out)
            *any_hard_out = any_hard;
        return limit;
}

int AoiMoveCoalesceLedger::LegacyBudgetBytesPerSecWholeHost() {
        double mbps = EgressBudgetMbpsFromEnv();
        int v = static_cast<int>(mbps * 1000000.0 / 8.0);
        if (v < 1)
            v = 1;
        return v;
}
