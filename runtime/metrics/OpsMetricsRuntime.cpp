/** 运行时采样回调、好友指标与存储延迟直方图。注册与读取使用同一份回调。 */
#include "OpsMetrics.h"
#include "OpsMetricText.h"
#include "ServerStats.h"
#include "AoiEvidence.h"
#include "ParkProbe.h"
#include "RecentSamples.h"

#include <algorithm>
#include <chrono>
#include <vector>

using ops_metric_text::Counter;
using ops_metric_text::Gauge;

namespace {
std::string (*g_reply_stage_prom)() = nullptr;
std::string (*g_control_outbox_prom)() = nullptr;
int64_t (*g_map_entity_count)() = nullptr;
void (*g_aoi_silence_sampler)(std::vector<int64_t> *, std::vector<int64_t> *) = nullptr;
void (*g_conn_silence_sampler)(std::vector<int64_t> *) = nullptr;
void (*g_aoi_motion_sampler)(int64_t *, int64_t *, std::vector<int64_t> *) = nullptr;
}  // namespace

void OpsMetrics::SetReplyStagePrometheus(std::string (*fn)()) { g_reply_stage_prom = fn; }

void OpsMetrics::SetMapEntityCount(int64_t (*fn)()) { g_map_entity_count = fn; }

void OpsMetrics::SetAoiSilenceSampler(void (*fn)(std::vector<int64_t> *, std::vector<int64_t> *)) {
    g_aoi_silence_sampler = fn;
}

void OpsMetrics::SetConnSilenceSampler(void (*fn)(std::vector<int64_t> *)) {
    g_conn_silence_sampler = fn;
}

void OpsMetrics::SetAoiMotionSampler(void (*fn)(int64_t *, int64_t *, std::vector<int64_t> *)) {
    g_aoi_motion_sampler = fn;
}

void OpsMetrics::SetControlOutboxPrometheus(std::string (*fn)()) { g_control_outbox_prom = fn; }


namespace {

void AppendEgressBudget(std::ostringstream &os) {
    const int64_t budget = ServerStats::egress_budget_bytes_per_sec.load(std::memory_order_relaxed);
    if (budget > 0) {
        os << "# HELP lunaserver_egress_budget_bytes_per_sec Configured game egress budget. Unit: bytes per second.\n"
              "# TYPE lunaserver_egress_budget_bytes_per_sec gauge\n"
              "lunaserver_egress_budget_bytes_per_sec "
           << budget << "\n";
        os << "# HELP lunaserver_egress_admitted_bytes_total Bytes confirmed written into the kernel for AOI MOVE. Unit: bytes.\n"
              "# TYPE lunaserver_egress_admitted_bytes_total counter\n"
              "lunaserver_egress_admitted_bytes_total "
           << ServerStats::egress_admitted_bytes.load(std::memory_order_relaxed) << "\n";
    }
}

void AppendSilenceSamples(std::ostringstream &os) {
    if (g_aoi_silence_sampler) {
        std::vector<int64_t> near;
        std::vector<int64_t> far;
        g_aoi_silence_sampler(&near, &far);
        auto emit_q = [&](const char *name, const std::vector<int64_t> &samples) {
            if (samples.empty())
                return;
            std::vector<int64_t> sorted = samples;
            std::sort(sorted.begin(), sorted.end());
            auto at = [&](double q) {
                size_t idx = static_cast<size_t>(q * static_cast<double>(sorted.size() - 1));
                if (idx >= sorted.size())
                    idx = sorted.size() - 1;
                return sorted[idx];
            };
            os << "# HELP " << name
               << "_p50_ms Entity position silence, 50th percentile. Unit: milliseconds.\n"
                  "# TYPE "
               << name << "_p50_ms gauge\n"
               << name << "_p50_ms " << at(0.50) << "\n";
            os << "# HELP " << name
               << "_p95_ms Entity position silence, 95th percentile. Unit: milliseconds.\n"
                  "# TYPE "
               << name << "_p95_ms gauge\n"
               << name << "_p95_ms " << at(0.95) << "\n";
            os << "# HELP " << name
               << "_p99_ms Entity position silence, 99th percentile. Unit: milliseconds.\n"
                  "# TYPE "
               << name << "_p99_ms gauge\n"
               << name << "_p99_ms " << at(0.99) << "\n";
            os << "# HELP " << name
               << "_max_ms Entity position silence, maximum. Unit: milliseconds.\n"
                  "# TYPE "
               << name << "_max_ms gauge\n"
               << name << "_max_ms " << sorted.back() << "\n";
        };
        emit_q("lunaserver_aoi_move_silence_near", near);
        emit_q("lunaserver_aoi_move_silence_far", far);
    }
    if (g_conn_silence_sampler) {
        std::vector<int64_t> per_conn;
        g_conn_silence_sampler(&per_conn);
        if (!per_conn.empty()) {
            std::sort(per_conn.begin(), per_conn.end());
            auto at = [&](double q) {
                size_t idx = static_cast<size_t>(q * static_cast<double>(per_conn.size() - 1));
                if (idx >= per_conn.size())
                    idx = per_conn.size() - 1;
                return per_conn[idx];
            };
            os << "# HELP lunaserver_aoi_move_conn_silence_ms Per-connection oldest unwritten position. Unit: milliseconds.\n"
                  "# TYPE lunaserver_aoi_move_conn_silence_ms gauge\n";
            os << "lunaserver_aoi_move_conn_silence_ms{quantile=\"0.5\"} " << at(0.50) << "\n";
            os << "lunaserver_aoi_move_conn_silence_ms{quantile=\"0.9\"} " << at(0.90) << "\n";
            os << "lunaserver_aoi_move_conn_silence_ms{quantile=\"0.99\"} " << at(0.99) << "\n";
            os << "lunaserver_aoi_move_conn_silence_ms{quantile=\"1\"} " << per_conn.back() << "\n";
        }
    }
}

void AppendMotionSamples(std::ostringstream &os) {
    if (g_aoi_motion_sampler) {
        int64_t moving = 0;
        int64_t stationary = 0;
        std::vector<int64_t> intervals;
        g_aoi_motion_sampler(&moving, &stationary, &intervals);
        if (moving + stationary > 0) {
            os << "# HELP lunaserver_aoi_moving_entities Connected entities whose x,z changed in the last 5 seconds.\n"
                  "# TYPE lunaserver_aoi_moving_entities gauge\n";
            os << "lunaserver_aoi_moving_entities " << moving << "\n";
            os << "# HELP lunaserver_aoi_stationary_entities Connected entities with no x,z change in the last 5 seconds.\n"
                  "# TYPE lunaserver_aoi_stationary_entities gauge\n";
            os << "lunaserver_aoi_stationary_entities " << stationary << "\n";
        }
        if (!intervals.empty()) {
            std::sort(intervals.begin(), intervals.end());
            auto at = [&](double q) {
                size_t idx = static_cast<size_t>(q * static_cast<double>(intervals.size() - 1));
                if (idx >= intervals.size())
                    idx = intervals.size() - 1;
                const int64_t ms = intervals[idx];
                return ms > 0 ? 1000.0 / static_cast<double>(ms) : 0.0;
            };
            os << "# HELP lunaserver_aoi_entity_event_hz Per-entity MOVE broadcast rate from the gap between sends. Unit: events per second.\n"
                  "# TYPE lunaserver_aoi_entity_event_hz gauge\n";
            os << "lunaserver_aoi_entity_event_hz{quantile=\"0.5\"} " << at(0.50) << "\n";
            os << "lunaserver_aoi_entity_event_hz{quantile=\"0.9\"} " << at(0.90) << "\n";
            os << "lunaserver_aoi_entity_event_hz{quantile=\"0.99\"} " << at(0.99) << "\n";
            os << "lunaserver_aoi_entity_event_hz{quantile=\"1\"} " << at(1.0) << "\n";
        }
    }
}

void AppendRecentGatewaySamples(std::ostringstream &os) {
    auto emit_recent = [&](const char *name, const char *unit, RecentSamples &samples) {
        if (samples.Empty())
            return;
        int64_t p50 = 0;
        int64_t p95 = 0;
        int64_t p99 = 0;
        if (!samples.Percentile(0.50, &p50) || !samples.Percentile(0.95, &p95) ||
            !samples.Percentile(0.99, &p99))
            return;
        os << "# HELP " << name << "_p50 " << unit << "\n# TYPE " << name << "_p50 gauge\n"
           << name << "_p50 " << p50 << "\n";
        os << "# HELP " << name << "_p95 " << unit << "\n# TYPE " << name << "_p95 gauge\n"
           << name << "_p95 " << p95 << "\n";
        os << "# HELP " << name << "_p99 " << unit << "\n# TYPE " << name << "_p99 gauge\n"
           << name << "_p99 " << p99 << "\n";
    };
    emit_recent("lunaserver_tcp_read_wake_bytes",
                "Bytes returned by one read on a game connection.", ReadWakeBytesSamples());
    emit_recent("lunaserver_gateway_onmessage_us", "Microseconds spent in one OnMessage call.",
                OnMessageUsSamples());
    emit_recent("lunaserver_gateway_batch_frames", "Frames observed in one OnMessage call.",
                BatchFramesSamples());
}

void AppendDbWaitHistogram(std::ostringstream &os) {
    os << "# HELP lunaserver_db_pool_wait_ms MySQL connection checkout latency.\n"
          "# TYPE lunaserver_db_pool_wait_ms histogram\n";
    auto bucket = [&](const char *le, uint64_t v) {
        os << "lunaserver_db_pool_wait_ms_bucket{le=\"" << le << "\"} " << v << "\n";
    };
    bucket("1", ServerStats::db_wait_le_1.load(std::memory_order_relaxed));
    bucket("5", ServerStats::db_wait_le_5.load(std::memory_order_relaxed));
    bucket("10", ServerStats::db_wait_le_10.load(std::memory_order_relaxed));
    bucket("50", ServerStats::db_wait_le_50.load(std::memory_order_relaxed));
    bucket("100", ServerStats::db_wait_le_100.load(std::memory_order_relaxed));
    bucket("500", ServerStats::db_wait_le_500.load(std::memory_order_relaxed));
    bucket("1000", ServerStats::db_wait_le_1000.load(std::memory_order_relaxed));
    bucket("+Inf", ServerStats::db_wait_le_inf.load(std::memory_order_relaxed));
    os << "lunaserver_db_pool_wait_ms_sum "
       << ServerStats::db_pool_wait_sum_ms.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_db_pool_wait_ms_count "
       << ServerStats::db_pool_wait_count.load(std::memory_order_relaxed) << "\n\n";
}

void AppendRedisWaitHistogram(std::ostringstream &os) {
    os << "# HELP lunaserver_redis_acquire_wait_ms Time spent waiting for a free Redis connection. Milliseconds.\n"
          "# TYPE lunaserver_redis_acquire_wait_ms histogram\n";
    os << "lunaserver_redis_acquire_wait_ms_bucket{le=\"1\"} "
       << ServerStats::redis_wait_le_1.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_redis_acquire_wait_ms_bucket{le=\"5\"} "
       << ServerStats::redis_wait_le_5.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_redis_acquire_wait_ms_bucket{le=\"20\"} "
       << ServerStats::redis_wait_le_20.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_redis_acquire_wait_ms_bucket{le=\"100\"} "
       << ServerStats::redis_wait_le_100.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_redis_acquire_wait_ms_bucket{le=\"500\"} "
       << ServerStats::redis_wait_le_500.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_redis_acquire_wait_ms_bucket{le=\"+Inf\"} "
       << ServerStats::redis_wait_le_inf.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_redis_acquire_wait_ms_sum "
       << ServerStats::redis_wait_sum_ms.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_redis_acquire_wait_ms_count "
       << ServerStats::redis_wait_count.load(std::memory_order_relaxed) << "\n";
}

void AppendSessionAcquireHistogram(std::ostringstream &os) {
    os << "# HELP lunaserver_session_acquire_ms AcquireSession latency. Milliseconds. Cumulative since process start.\n"
          "# TYPE lunaserver_session_acquire_ms histogram\n";
    os << "lunaserver_session_acquire_ms_bucket{le=\"5\"} "
       << ServerStats::session_acquire_le_5.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_session_acquire_ms_bucket{le=\"20\"} "
       << ServerStats::session_acquire_le_20.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_session_acquire_ms_bucket{le=\"100\"} "
       << ServerStats::session_acquire_le_100.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_session_acquire_ms_bucket{le=\"500\"} "
       << ServerStats::session_acquire_le_500.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_session_acquire_ms_bucket{le=\"+Inf\"} "
       << ServerStats::session_acquire_le_inf.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_session_acquire_ms_sum "
       << ServerStats::session_acquire_sum_ms.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_session_acquire_ms_count "
       << ServerStats::session_acquire_count.load(std::memory_order_relaxed) << "\n";
}

void AppendRuntimeSamples(std::ostringstream &os) {
    AppendEgressBudget(os);
    AppendSilenceSamples(os);
    AppendMotionSamples(os);
    {
        const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
        ParkProbe::WritePrometheus(os, now);
        AoiEvidenceWritePrometheus(os);
    }
    AppendRecentGatewaySamples(os);
    Counter(os, "lunaserver_tcp_eagain_total", "TCP writes that returned EAGAIN or EWOULDBLOCK.",
        ServerStats::tcp_eagain.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_tcp_write_error_total", "TCP writes that failed and closed the connection.",
        ServerStats::tcp_write_error.load(std::memory_order_relaxed));
    Gauge(os, "lunaserver_tcp_conn_sendq_max_bytes",
          "Largest single-connection kernel send queue observed since process start.",
          static_cast<int64_t>(ServerStats::tcp_conn_sendq_max.load(std::memory_order_relaxed)));
    Counter(os, "lunaserver_login_stage_reject_auth_total", "Auth stage admission rejects.",
        ServerStats::login_stage_reject_auth.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_session_grace_expire_total", "Disconnected sessions past grace.",
        ServerStats::session_grace_expire.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_player_transfer_abort_total", "Player transfers rolled back after TTL.",
        ServerStats::player_transfer_abort.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_route_apply_rejected_total", "Gateway route updates dropped as stale.",
        ServerStats::route_apply_rejected.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_session_replace_total", "Connections notified for session replace.",
        ServerStats::session_replace_count.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_session_replace_notify_failed_total", "Session replace notify had no frame.",
        ServerStats::session_replace_notify_failed.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_redis_lua_errors_total", "Redis Lua EVAL returned an error.",
        ServerStats::redis_lua_errors.load(std::memory_order_relaxed));
}

void AppendFriendMetrics(std::ostringstream &os) {
    os << "# HELP lunaserver_friend_request_total Friend apply results.\n"
          "# TYPE lunaserver_friend_request_total counter\n";
    os << "lunaserver_friend_request_total{result=\"ok\"} "
       << ServerStats::friend_request_ok.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_friend_request_total{result=\"denied\"} "
       << ServerStats::friend_request_denied.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_friend_request_total{result=\"error\"} "
       << ServerStats::friend_request_error.load(std::memory_order_relaxed) << "\n";
    Counter(os, "lunaserver_friend_accept_total", "Friend accepts that committed.",
        ServerStats::friend_accept_total.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_friend_delete_total", "Friend deletes that committed.",
        ServerStats::friend_delete_total.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_friend_block_total", "Friend blocks that committed.",
        ServerStats::friend_block_total.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_friend_gamedb_error_total", "Friend GameDB calls that failed.",
        ServerStats::friend_gamedb_error.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_friend_transaction_conflict_total",
        "Friend ops that hit ERR_RELATION_CONFLICT.",
        ServerStats::friend_transaction_conflict.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_friend_replay_append_fail_total", "Reliable friend push could not be stored.",
        ServerStats::friend_replay_append_fail.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_friend_cache_hit_total", "Friend id cache hits.",
        ServerStats::friend_cache_hit.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_friend_cache_miss_total", "Friend id cache misses.",
        ServerStats::friend_cache_miss.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_friend_block_gate_cache_hit_total", "Whisper block cache hits.",
        ServerStats::friend_block_gate_cache_hit.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_friend_block_gate_cache_miss_total", "Whisper block cache misses.",
        ServerStats::friend_block_gate_cache_miss.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_friend_block_gate_degraded_total",
        "Whisper allowed because the block cache was down.",
        ServerStats::friend_block_gate_degraded.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_friend_presence_queue_drop_total",
        "Presence updates dropped because the queue was full.",
        ServerStats::friend_presence_queue_drop.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_friend_presence_coalesced_total", "Presence updates merged inside the window.",
        ServerStats::friend_presence_coalesced.load(std::memory_order_relaxed));
    os << "# HELP lunaserver_friend_presence_batch_size Last presence PushBatch size.\n"
          "# TYPE lunaserver_friend_presence_batch_size gauge\n";
    os << "lunaserver_friend_presence_batch_size "
       << ServerStats::friend_presence_batch_size.load(std::memory_order_relaxed) << "\n";
    os << "# HELP lunaserver_friend_push_success Friend pushes accepted by a gateway.\n"
          "# TYPE lunaserver_friend_push_success counter\n";
    os << "lunaserver_friend_push_success{type=\"request\"} "
       << ServerStats::friend_push_ok_request.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_friend_push_success{type=\"added\"} "
       << ServerStats::friend_push_ok_added.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_friend_push_success{type=\"removed\"} "
       << ServerStats::friend_push_ok_removed.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_friend_push_success{type=\"presence\"} "
       << ServerStats::friend_push_ok_presence.load(std::memory_order_relaxed) << "\n";
    os << "# HELP lunaserver_friend_push_fail Friend pushes a gateway rejected.\n"
          "# TYPE lunaserver_friend_push_fail counter\n";
    os << "lunaserver_friend_push_fail{type=\"request\"} "
       << ServerStats::friend_push_fail_request.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_friend_push_fail{type=\"added\"} "
       << ServerStats::friend_push_fail_added.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_friend_push_fail{type=\"removed\"} "
       << ServerStats::friend_push_fail_removed.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_friend_push_fail{type=\"presence\"} "
       << ServerStats::friend_push_fail_presence.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_friend_list_latency_ms_sum "
       << ServerStats::friend_list_latency_ms_sum.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_friend_list_latency_count "
       << ServerStats::friend_list_latency_count.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_friend_gamedb_latency_ms_sum "
       << ServerStats::friend_gamedb_latency_ms_sum.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_friend_gamedb_latency_count "
       << ServerStats::friend_gamedb_latency_count.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_friend_online_batch_latency_ms_sum "
       << ServerStats::friend_online_batch_latency_ms_sum.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_friend_online_batch_latency_count "
       << ServerStats::friend_online_batch_latency_count.load(std::memory_order_relaxed) << "\n";
}

void AppendStorageMetrics(std::ostringstream &os) {
    Counter(os, "lunaserver_db_pool_exhausted_total", "MySQL pool wait timed out with no connection.",
        ServerStats::db_pool_exhausted.load(std::memory_order_relaxed));
    AppendDbWaitHistogram(os);
    if (g_map_entity_count)
        ServerStats::map_entities.store(g_map_entity_count(), std::memory_order_relaxed);
    Gauge(os, "lunaserver_map_entities", "Entities currently placed on map instances in this process.",
          ServerStats::map_entities.load(std::memory_order_relaxed));
    Gauge(os, "lunaserver_redis_pool_active", "Redis connections currently checked out.",
          ServerStats::redis_pool_active.load(std::memory_order_relaxed));
    Gauge(os, "lunaserver_redis_pool_free", "Redis connections sitting idle in the pool.",
          ServerStats::redis_pool_free.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_redis_acquire_timeout_total", "Redis pool borrows that gave up waiting.",
        ServerStats::redis_acquire_timeout.load(std::memory_order_relaxed));
    AppendRedisWaitHistogram(os);
    Counter(os, "lunaserver_session_fence_reject_total",
        "Acquire/validate calls rejected because the session token did not match.",
        ServerStats::session_fence_reject.load(std::memory_order_relaxed));
    AppendSessionAcquireHistogram(os);
    Counter(os, "lunaserver_gamedb_idempotent_hit_total",
        "Asset mutations that reused an existing idempotency row.",
        ServerStats::gamedb_idempotent_hit.load(std::memory_order_relaxed));
    Gauge(os, "lunaserver_mysql_pool_in_use", "MySQL connections currently checked out.",
          ServerStats::mysql_pool_in_use.load(std::memory_order_relaxed));
    Gauge(os, "lunaserver_mysql_pool_idle", "MySQL connections sitting idle in the pool.",
          ServerStats::mysql_pool_idle.load(std::memory_order_relaxed));
    if (g_reply_stage_prom)
        os << g_reply_stage_prom();
    if (g_control_outbox_prom)
        os << g_control_outbox_prom();
}

}  // namespace

void OpsMetrics::AppendPrometheusRuntimeMisc(std::ostringstream &os) const {
    AppendRuntimeSamples(os);
    AppendFriendMetrics(os);
    AppendStorageMetrics(os);
}
