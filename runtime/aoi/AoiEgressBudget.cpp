/**
 * @file AoiEgressBudget.cpp
 * @brief 每网关出口预算字节/秒。从 AoiMoveCoalesceLedger.h 原样搬出函数体。
 */

#include "AoiEgressBudget.h"
#include "AoiMoveCoalesceLedger.h"

#include <cmath>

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
        size_t waiting = 0;
        size_t ready_entities = 0;
        int64_t oldest_near_age = 0;
        if (!legacy_) {
            for (const auto &kv : entities_) {
                if (kv.second.in_flight || kv.second.pending_since_ms <= 0)
                    continue;
                ++ready_entities;
                const int64_t age = now - kv.second.pending_since_ms;
                if (kv.second.layer == 1) {
                    if (age > oldest_near_age)
                        oldest_near_age = age;
                    if (age >= kNearWatchMs)
                        ++waiting;
                }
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
        const int floor_percent = enforce_budget_ ? EgressMoveFloorPercent() : 0;
        const int floor_rate = floor_percent > 0 ? (budget * floor_percent / 100) : 0;
        const int min_event_wire = est_bytes + kOnWireHeaderBytes;
        SyncTokenBucket(now, ceiling, floor_rate, min_event_wire);

        // 连续令牌桶可用额度：强制预算下取共享桶与 MOVE 保底桶的较大值；不突破总预算上限。
        const double avail_tokens =
            enforce_budget_ ? std::max(shared_tokens_, floor_tokens_) : shared_tokens_;
        const int remain = avail_tokens > 0.0 ? static_cast<int>(avail_tokens) : 0;
        pick_wire_limit_ = enforce_budget_ && !legacy_ ? remain : -1;
        int limit = aoi::MoveEventLimit(remain, est_bytes, max_n, legacy_, oldest,
                                        kOnWireHeaderBytes);
        // P0-02 Phase 2: 避免单实体微滴发包（1.17 人/帧时 53% 预算浪费在 66B 头部）。
        // 当槽内有 >=3 人待发、调用方允许 >=3 人、桶上限装得下多实体且近距最老等待 < 280ms 时，
        // 短暂积攒至 3 人一帧（约 240B），同字节预算下实体吞吐提升 ~50%，绝不推迟超 280ms 的实体。
        const int max_bucket_burst = std::max(token_shared_burst_, token_floor_burst_);
        const int desired_events =
            (enforce_budget_ && !legacy_ && max_n >= 3 && ready_entities >= 3) ? 3 : 1;
        const int desired_wire =
            std::min(max_bucket_burst, desired_events * est_bytes + kOnWireHeaderBytes);
        // 首帧（last_written_flush_ms_ == 0）或距上次写出已超 900ms 时立即发包不等待；
        // 其余场景槽内 >=3 人且仅够发 1 人时短暂攒至 3 人一帧（~240B），避免 53% 头部浪费。
        const bool can_batch_hold =
            enforce_budget_ && !legacy_ && last_written_flush_ms_ > 0 &&
            (now - last_written_flush_ms_) < 900 && desired_events >= 3 &&
            desired_wire > min_event_wire;
        if (can_batch_hold && limit > 0 && limit < desired_events && remain < desired_wire) {
            limit = 0;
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
            if (waiting)
                near_move::budget_wait.fetch_add(waiting, std::memory_order_relaxed);
            // 按令牌补充速率精确计算凑齐目标帧（新鲜待发凑 3 人帧，超过 280ms 立即按 1 人帧唤醒）所需时长。
            const int wake_wire = can_batch_hold ? desired_wire : min_event_wire;
            int64_t computed_wait = 350;
            if (ceiling > 0) {
                const double deficit = static_cast<double>(wake_wire) - shared_tokens_;
                const int64_t w_shared =
                    deficit <= 0.0
                        ? 50
                        : static_cast<int64_t>(
                              std::ceil(deficit * 1000.0 / static_cast<double>(ceiling)));
                if (w_shared < computed_wait)
                    computed_wait = w_shared;
            }
            if (enforce_budget_ && floor_rate > 0) {
                const double deficit = static_cast<double>(wake_wire) - floor_tokens_;
                const int64_t w_floor =
                    deficit <= 0.0
                        ? 50
                        : static_cast<int64_t>(
                              std::ceil(deficit * 1000.0 / static_cast<double>(floor_rate)));
                if (w_floor < computed_wait)
                    computed_wait = w_floor;
            }
            if (computed_wait < 50)
                computed_wait = 50;
            if (computed_wait > 350)
                computed_wait = 350;
            near_move::budget_wait_ms_sum.fetch_add(static_cast<uint64_t>(computed_wait),
                                                    std::memory_order_relaxed);
            near_move::budget_wait_ms_count.fetch_add(1, std::memory_order_relaxed);
            if (wait_ms)
                *wait_ms = computed_wait;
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
