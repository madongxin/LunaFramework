/**
 * @file OpsMetrics.cpp
 * @brief OpsMetrics 实现：运维计数累加与文本导出
 */

#include "AoiLeaveReason.h"
#include "AoiEvidence.h"
#include "OpsMetrics.h"

#include "ParkProbe.h"
#include "PushAdmit.h"
#include "RecentSamples.h"
#include "ServerStats.h"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace {
std::mutex g_err_mu;
std::unordered_map<std::string, uint64_t> g_err_counts;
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

OpsMetrics &OpsMetrics::Instance() {
    static OpsMetrics g;
    return g;
}

void OpsMetrics::IncReliablePushReject(int reason) {
    if (reason < 1 || reason > 10)
        return;
    reliable_push_reject_[reason].fetch_add(1, std::memory_order_relaxed);
}

void OpsMetrics::IncReliableReplayPending(const char *reason) {
    int slot = 0;
    if (reason && std::string(reason) == "closed")
        slot = 1;
    else if (reason && std::string(reason) == "overflow")
        slot = 2;
    reliable_replay_pending_[slot].fetch_add(1, std::memory_order_relaxed);
}

void OpsMetrics::NoteReliableOutboxDepth(int64_t depth) {
    if (depth < 0)
        depth = 0;
    reliable_outbox_current_.store(depth, std::memory_order_relaxed);
    int64_t prev = reliable_outbox_peak_.load(std::memory_order_relaxed);
    while (depth > prev &&
           !reliable_outbox_peak_.compare_exchange_weak(prev, depth, std::memory_order_relaxed)) {
    }
}

void OpsMetrics::IncSlowReply(const char *kind) {
    if (kind && std::string(kind) == "push_ack")
        slow_reply_push_ack_.fetch_add(1, std::memory_order_relaxed);
    else
        slow_reply_heartbeat_.fetch_add(1, std::memory_order_relaxed);
}

void OpsMetrics::IncErrorCode(const std::string &code) {
    const std::string key = code.empty() ? "ERR_INTERNAL" : code;
    std::lock_guard<std::mutex> lk(g_err_mu);
    g_err_counts[key] += 1;
}

std::string OpsMetrics::PrometheusText() const {
    std::ostringstream os;
    AppendPrometheusSessionNet(os);
    AppendPrometheusAoiPush(os);
    AppendPrometheusRuntimeMisc(os);
    return os.str();
}

void OpsMetrics::AppendPrometheusSessionNet(std::ostringstream &os) const {
    auto ctr = [&](const char *name, const char *help, uint64_t v) {
        os << "# HELP " << name << " " << help << "\n# TYPE " << name << " counter\n"
           << name << " " << v << "\n\n";
    };
    auto gauge = [&](const char *name, const char *help, int64_t v) {
        os << "# HELP " << name << " " << help << "\n# TYPE " << name << " gauge\n"
           << name << " " << v << "\n\n";
    };
    ctr("lunaserver_tcp_connect_total", "Accepted TCP connections.",
        tcp_connect_.load(std::memory_order_relaxed));
    ctr("lunaserver_tcp_disconnect_total", "TCP disconnects.",
        tcp_disconnect_.load(std::memory_order_relaxed));
    ctr("lunaserver_tcp_illegal_frame_total", "Invalid protocol frames.",
        illegal_frame_.load(std::memory_order_relaxed));
    ctr("lunaserver_login_ok_total", "Login successes.", login_ok_.load(std::memory_order_relaxed));
    ctr("lunaserver_login_fail_total", "Login failures.",
        login_fail_.load(std::memory_order_relaxed));
    ctr("lunaserver_reconnect_ok_total", "Reconnect successes.",
        reconnect_ok_.load(std::memory_order_relaxed));
    ctr("lunaserver_reconnect_fail_total", "Reconnect failures.",
        reconnect_fail_.load(std::memory_order_relaxed));
    ctr("lunaserver_register_ok_total", "Register successes.",
        register_ok_.load(std::memory_order_relaxed));
    ctr("lunaserver_register_fail_total", "Register failures.",
        register_fail_.load(std::memory_order_relaxed));
    ctr("lunaserver_fence_reject_total", "Session fence rejects.",
        fence_reject_.load(std::memory_order_relaxed));
    ctr("lunaserver_drain_reject_total", "Rejected while draining.",
        drain_reject_.load(std::memory_order_relaxed));
    ctr("lunaserver_push_accepted_total", "Push accepted.",
        push_accepted_.load(std::memory_order_relaxed));
    ctr("lunaserver_push_rejected_total", "Push rejected.",
        push_rejected_.load(std::memory_order_relaxed));
    os << "# HELP lunaserver_reliable_push_reject_total Reliable AOI/push rejects by reason.\n"
          "# TYPE lunaserver_reliable_push_reject_total counter\n";
    for (int reason = 1; reason <= 10; ++reason) {
        os << "lunaserver_reliable_push_reject_total{reason=\""
           << PushAdmitReasonName(static_cast<PushAdmitReason>(reason)) << "\"} "
           << reliable_push_reject_[reason].load(std::memory_order_relaxed) << "\n";
    }
    os << "\n";
    ctr("lunaserver_push_ack_ok_total", "Reliable push ACK ok.",
        push_ack_ok_.load(std::memory_order_relaxed));
    ctr("lunaserver_push_ack_duplicate_total", "Reliable push ACK duplicate.",
        push_ack_duplicate_.load(std::memory_order_relaxed));
    ctr("lunaserver_push_ack_ahead_rejected_total", "Reliable push ACK ahead of server_seq.",
        push_ack_ahead_rejected_.load(std::memory_order_relaxed));
    ctr("lunaserver_push_ack_stale_rejected_total", "Reliable push ACK behind last_ack.",
        push_ack_stale_rejected_.load(std::memory_order_relaxed));
    ctr("lunaserver_push_ack_gap_total",
        "Reliable push ACK rejected because a seq is missing inside the replay window.",
        push_ack_gap_.load(std::memory_order_relaxed));
    ctr("lunaserver_push_send_deferred_total",
        "Reliable push accepted onto the connection loop after the enqueue wait.",
        push_send_deferred_.load(std::memory_order_relaxed));
    os << "# HELP lunaserver_reliable_replay_pending_total Reliable frames held for an in-order resend.\n"
          "# TYPE lunaserver_reliable_replay_pending_total counter\n";
    os << "lunaserver_reliable_replay_pending_total{reason=\"buffer_full\"} "
       << reliable_replay_pending_[0].load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_reliable_replay_pending_total{reason=\"closed\"} "
       << reliable_replay_pending_[1].load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_reliable_replay_pending_total{reason=\"overflow\"} "
       << reliable_replay_pending_[2].load(std::memory_order_relaxed) << "\n\n";
    ctr("lunaserver_reliable_resend_total",
        "Reliable frames written after an earlier send failure.",
        reliable_resend_.load(std::memory_order_relaxed));
    ctr("lunaserver_reliable_outbox_overflow_total",
        "Connections closed because the reliable outbox exceeded its cap.",
        reliable_outbox_overflow_.load(std::memory_order_relaxed));
    ctr("lunaserver_reliable_send_fail_buf_bytes_sum",
        "Sum of output-buffer bytes when a reliable send failed. Divide by the count.",
        reliable_send_fail_bytes_.load(std::memory_order_relaxed));
    ctr("lunaserver_reliable_send_fail_buf_count",
        "Reliable send failures that recorded an output-buffer size.",
        reliable_send_fail_count_.load(std::memory_order_relaxed));
    gauge("lunaserver_reliable_outbox_peak", "Peak reliable frames waiting on one connection.",
          reliable_outbox_peak_.load(std::memory_order_relaxed));
    gauge("lunaserver_reliable_outbox_current",
          "Reliable frames waiting on the connection last updated.",
          reliable_outbox_current_.load(std::memory_order_relaxed));
    os << "# HELP lunaserver_slow_reply_total Heartbeat or PushAck replies that took at least 500ms to write.\n"
          "# TYPE lunaserver_slow_reply_total counter\n";
    os << "lunaserver_slow_reply_total{kind=\"heartbeat\"} "
       << slow_reply_heartbeat_.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_slow_reply_total{kind=\"push_ack\"} "
       << slow_reply_push_ack_.load(std::memory_order_relaxed) << "\n\n";
    ctr("lunaserver_identity_mismatch_total", "Client player_id mismatch vs trusted binding.",
        identity_mismatch_.load(std::memory_order_relaxed));
    ctr("lunaserver_queue_overload_total", "PlayerSerialQueue TryPost rejected.",
        queue_overload_.load(std::memory_order_relaxed));
    ctr("lunaserver_command_forbidden_total", "Client command policy rejects.",
        command_forbidden_.load(std::memory_order_relaxed));
    ctr("lunaserver_hello_ok_total", "ClientHello successes.",
        hello_ok_.load(std::memory_order_relaxed));
    ctr("lunaserver_hello_fail_total", "ClientHello failures.",
        hello_fail_.load(std::memory_order_relaxed));
    ctr("lunaserver_heartbeat_ok_total", "Heartbeat successes.",
        heartbeat_ok_.load(std::memory_order_relaxed));
    ctr("lunaserver_heartbeat_limited_total", "Heartbeat rate-limited.",
        heartbeat_limited_.load(std::memory_order_relaxed));
    ctr("lunaserver_heartbeat_soft_drop_total",
        "Heartbeat reply soft-dropped (send_buf high water; TCP kept).",
        heartbeat_soft_drop_.load(std::memory_order_relaxed));
    ctr("lunaserver_reply_generated_total",
        "Heartbeat and RPC replies the gateway tried to send. Cumulative.",
        reply_generated_.load(std::memory_order_relaxed));
    ctr("lunaserver_reply_queue_accepted_total",
        "Replies accepted into the connection send buffer or written immediately. Not kernel-complete.",
        reply_queue_accepted_.load(std::memory_order_relaxed));
    ctr("lunaserver_reply_soft_drop_total",
        "RPC/auth reply soft-dropped instead of closing TCP for backpressure.",
        reply_soft_drop_.load(std::memory_order_relaxed));
    ctr("lunaserver_idle_timeout_total", "TCP idle timeout closes (bound connections).",
        idle_timeout_.load(std::memory_order_relaxed));
    ctr("lunaserver_unbound_timeout_total",
        "TCP closes for connections that never bound a player (hello/login churn).",
        unbound_timeout_.load(std::memory_order_relaxed));
    ctr("lunaserver_conn_rate_limited_total", "Per-IP connect rate rejects.",
        conn_rate_limited_.load(std::memory_order_relaxed));
    {
        std::lock_guard<std::mutex> lk(g_err_mu);
        os << "# HELP lunaserver_error_code_total Public error_code responses.\n"
              "# TYPE lunaserver_error_code_total counter\n";
        for (const auto &kv : g_err_counts)
            os << "lunaserver_error_code_total{code=\"" << kv.first << "\"} " << kv.second << "\n";
        os << "\n";
    }
    gauge("lunaserver_online_players", "Bound unique players on this Gateway.",
          online_players_.load(std::memory_order_relaxed));
    gauge("lunaserver_session_online_players",
          "Redis Session ONLINE set size (meaningful on role=session).",
          session_online_players_.load(std::memory_order_relaxed));
    gauge("lunaserver_line_occupancy_total", "Sum of map:occ SCARD across LINE instances.",
          line_occupancy_total_.load(std::memory_order_relaxed));
    gauge("lunaserver_ghost_occupancy",
          "max(0, line_occupancy_total - session_online); softcap ghosts.",
          ghost_occupancy_.load(std::memory_order_relaxed));
    gauge("lunaserver_aoi_push_backlog",
          "AOI batches still queued, not yet taken by the worker. Instantaneous.",
          aoi_push_backlog_.load(std::memory_order_relaxed));
    gauge("lunaserver_aoi_worker_inflight",
          "AOI batches taken by the worker and not yet finished publishing. Instantaneous.",
          aoi_worker_inflight_.load(std::memory_order_relaxed));
    gauge("lunaserver_aoi_batch_oldest_age_ms",
          "Age of the oldest AOI batch when the worker last took the queue. Milliseconds.",
          aoi_batch_oldest_age_ms_.load(std::memory_order_relaxed));
    if (aoi_worker_threads_.load(std::memory_order_relaxed) >= 0) {
        gauge("lunaserver_aoi_worker_threads", "AOI publish lane threads in this process.",
              aoi_worker_threads_.load(std::memory_order_relaxed));
    }
    if (brpc_worker_threads_.load(std::memory_order_relaxed) >= 0) {
        gauge("lunaserver_brpc_worker_threads", "bthread workers after brpc Server::Start.",
              brpc_worker_threads_.load(std::memory_order_relaxed));
    }
    ctr("lunaserver_aoi_move_shed_total",
        "AOI MOVE events dropped because the publish queue exceeded its cap. Cumulative events.",
        aoi_move_shed_.load(std::memory_order_relaxed));
    ctr("lunaserver_safe_pos_deferred_total",
        "Last-safe flushes posted off the map mailbox. Cumulative.",
        safe_pos_deferred_.load(std::memory_order_relaxed));
    ctr("lunaserver_safe_pos_defer_fail_total",
        "Last-safe flushes left dirty because the offload queue was full. Cumulative.",
        safe_pos_defer_fail_.load(std::memory_order_relaxed));
    ctr("lunaserver_move_overloaded_total",
        "Move dispatches rejected with ERR_OVERLOADED before HandleMove. Cumulative.",
        move_overloaded_.load(std::memory_order_relaxed));
    ctr("lunaserver_pushbatch_total",
        "Synchronous Gateway PushBatch calls from GameLogic. Cumulative.",
        pushbatch_total_.load(std::memory_order_relaxed));
    ctr("lunaserver_pushbatch_ms_sum", "Sum of PushBatch call durations. Cumulative milliseconds.",
        pushbatch_ms_sum_.load(std::memory_order_relaxed));
    ctr("lunaserver_pushbatch_slow_total", "PushBatch calls that took at least 200ms. Cumulative.",
        pushbatch_slow_.load(std::memory_order_relaxed));
    gauge(
        "lunaserver_pushbatch_last_ms",
        "Duration of the most recent PushBatch call. Milliseconds. Kept for one version; use lunaserver_pushbatch_duration_ms histogram.",
        pushbatch_last_ms_.load(std::memory_order_relaxed));
    os << "# HELP lunaserver_pushbatch_duration_ms PushBatch call latency. Milliseconds. Cumulative since process start.\n"
          "# TYPE lunaserver_pushbatch_duration_ms histogram\n";
    os << "lunaserver_pushbatch_duration_ms_bucket{le=\"5\"} "
       << pushbatch_le_5_.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_pushbatch_duration_ms_bucket{le=\"10\"} "
       << pushbatch_le_10_.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_pushbatch_duration_ms_bucket{le=\"50\"} "
       << pushbatch_le_50_.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_pushbatch_duration_ms_bucket{le=\"200\"} "
       << pushbatch_le_200_.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_pushbatch_duration_ms_bucket{le=\"1000\"} "
       << pushbatch_le_1000_.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_pushbatch_duration_ms_bucket{le=\"+Inf\"} "
       << pushbatch_le_inf_.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_pushbatch_duration_ms_sum "
       << pushbatch_ms_sum_.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_pushbatch_duration_ms_count "
       << pushbatch_total_.load(std::memory_order_relaxed) << "\n";
    gauge("lunaserver_gateway_tcp_connections", "Current game TCP sockets (including pre-auth).",
          gateway_tcp_connections_.load(std::memory_order_relaxed));
    ctr("lunaserver_gateway_rx_bytes_total", "Game TCP bytes received (client → Gateway).",
        gateway_rx_bytes_.load(std::memory_order_relaxed));
    ctr("lunaserver_gateway_tx_bytes_total", "Game TCP bytes sent (Gateway → client).",
        gateway_tx_bytes_.load(std::memory_order_relaxed));
    ctr("lunaserver_gateway_rx_frames_total", "Game TCP frames received.",
        gateway_rx_frames_.load(std::memory_order_relaxed));
    ctr("lunaserver_gateway_tx_frames_total", "Game TCP frames sent.",
        gateway_tx_frames_.load(std::memory_order_relaxed));
    gauge("lunaserver_outbox_backlog", "Unpublished outbox rows (GameDB).",
          outbox_backlog_.load(std::memory_order_relaxed));
    gauge("lunaserver_mailbox_pending", "PlayerSerialQueue pending_global.",
          mailbox_pending_.load(std::memory_order_relaxed));
    gauge("lunaserver_rpc_offload_pending", "Gateway EnterMap offload queue depth.",
          rpc_offload_pending_.load(std::memory_order_relaxed));
    gauge("lunaserver_rpc_offload_fast_pending", "Gateway Login/Reconnect fast-queue depth.",
          rpc_offload_fast_pending_.load(std::memory_order_relaxed));
    ctr("lunaserver_placement_recover_ok_total", "Placement auto recover success.",
        placement_recover_ok_.load(std::memory_order_relaxed));
    ctr("lunaserver_placement_recover_fail_total", "Placement auto recover failure.",
        placement_recover_fail_.load(std::memory_order_relaxed));
    ctr("lunaserver_gamedb_unknown_result_total", "GameDB write unknown-result outcomes.",
        gamedb_unknown_result_.load(std::memory_order_relaxed));
    ctr("lunaserver_logic_discover_not_ready_total",
        "GameLogic discover skipped (registry not ready).",
        logic_discover_not_ready_.load(std::memory_order_relaxed));
    ctr("lunaserver_logic_discover_fail_total", "GameLogic discover RPC/IO failed (snapshot kept).",
        logic_discover_fail_.load(std::memory_order_relaxed));
    ctr("lunaserver_logic_discover_empty_total",
        "GameLogic discover succeeded with zero instances.",
        logic_discover_empty_.load(std::memory_order_relaxed));
    ctr("lunaserver_logic_discover_ok_total", "GameLogic discover succeeded nonempty.",
        logic_discover_ok_.load(std::memory_order_relaxed));
    ctr("lunaserver_disconnect_accepted_total", "Disconnect mark accepted (queue or rpc).",
        disconnect_accepted_.load(std::memory_order_relaxed));
    ctr("lunaserver_disconnect_dropped_total", "Disconnect mark dropped after fallback fail.",
        disconnect_dropped_.load(std::memory_order_relaxed));
    ctr("lunaserver_disconnect_retried_total", "Disconnect mark rpc fallback after queue full.",
        disconnect_retried_.load(std::memory_order_relaxed));
    ctr("lunaserver_disconnect_compensated_total", "Disconnect mark executed by async worker.",
        disconnect_compensated_.load(std::memory_order_relaxed));
    ctr("lunaserver_disconnect_failed_total", "Disconnect mark failed.",
        disconnect_failed_.load(std::memory_order_relaxed));
    ctr("lunaserver_kick_gateway_attempt_total", "Session Kick best-effort GatewayKick.",
        kick_gateway_attempt_.load(std::memory_order_relaxed));
    ctr("lunaserver_move_err_stale_seq_total", "Move or dispatch rejected with ERR_STALE_SEQ.",
        ServerStats::move_err_stale_seq.load(std::memory_order_relaxed));
    ctr("lunaserver_move_speed_clamp_total",
        "Move requests clamped to legal distance instead of ERR_MOVE_TOO_FAST.",
        ServerStats::move_speed_clamp.load(std::memory_order_relaxed));
    ctr("lunaserver_move_walk_slide_total",
        "Move landing cell unwalkable; accepted after sliding onto the walk grid.",
        ServerStats::move_walk_slide.load(std::memory_order_relaxed));
    ctr("lunaserver_aoi_candidate_sum", "Sum of AOI candidate counts.",
        ServerStats::aoi_candidate_sum.load(std::memory_order_relaxed));
    ctr("lunaserver_aoi_lock_wait_us_sum",
        "Microseconds spent waiting to acquire an AOI instance lock. Does not include time holding the lock.",
        ServerStats::aoi_lock_wait_us_sum.load(std::memory_order_relaxed));
    ctr("lunaserver_aoi_lock_hold_us_sum",
        "Microseconds spent holding an AOI instance lock, measured when LockInst's guard is released.",
        ServerStats::aoi_lock_hold_us_sum.load(std::memory_order_relaxed));
    ctr("lunaserver_aoi_lock_samples_total",
        "Number of AOI instance lock acquisitions. Wait and hold sums share this count.",
        ServerStats::aoi_lock_samples.load(std::memory_order_relaxed));
    ctr("lunaserver_aoi_visible_query_us_sum", "Sum of VisibleIds microseconds.",
        ServerStats::aoi_visible_query_us_sum.load(std::memory_order_relaxed));
    ctr("lunaserver_aoi_sub_enter_total", "AOI subscription ENTER events.",
        ServerStats::aoi_sub_enter.load(std::memory_order_relaxed));
    ctr("lunaserver_aoi_sub_leave_total", "AOI subscription LEAVE events.",
        ServerStats::aoi_sub_leave.load(std::memory_order_relaxed));
    ctr("lunaserver_aoi_leave_retry_expired_total",
        "LEAVE retries dropped after the configured maximum age. Unit: events.",
        ServerStats::aoi_leave_retry_expired.load(std::memory_order_relaxed));
    os << "# HELP lunaserver_aoi_leave_total AOI LEAVE events by reason. Unit: events.\n"
          "# TYPE lunaserver_aoi_leave_total counter\n";
    for (int i = 0; i < static_cast<int>(AoiLeaveReason::Count); ++i) {
        const auto reason = static_cast<AoiLeaveReason>(i);
        os << "lunaserver_aoi_leave_total{reason=\"" << AoiLeaveReasonName(reason) << "\"} "
           << ServerStats::aoi_leave_by_reason[i].load(std::memory_order_relaxed) << "\n";
    }
    if (ServerStats::aoi_present_slice_us_max.load(std::memory_order_relaxed) > 0) {
        os << "# HELP lunaserver_aoi_present_slice_us_max Longest AdvancePresented lock slice in this process. Unit: microseconds.\n"
              "# TYPE lunaserver_aoi_present_slice_us_max gauge\n"
           << "lunaserver_aoi_present_slice_us_max "
           << ServerStats::aoi_present_slice_us_max.load(std::memory_order_relaxed) << "\n";
    }
    os << "# HELP lunaserver_aoi_unexpected_leave_total "
          "LEAVE while the subject is still inside the enter radius and still connected. Unit: events.\n"
          "# TYPE lunaserver_aoi_unexpected_leave_total counter\n"
       << "lunaserver_aoi_unexpected_leave_total "
       << ServerStats::aoi_unexpected_leave.load(std::memory_order_relaxed) << "\n";
}

void OpsMetrics::AppendPrometheusAoiPush(std::ostringstream &os) const {
    auto ctr = [&](const char *name, const char *help, uint64_t v) {
        os << "# HELP " << name << " " << help << "\n# TYPE " << name << " counter\n"
           << name << " " << v << "\n\n";
    };
    if (ServerStats::aoi_cap_evict.load(std::memory_order_relaxed) > 0)
        ctr("lunaserver_aoi_cap_evict_total",
            "Times a visible entity was evicted by the interest cap. Unit: events.",
            ServerStats::aoi_cap_evict.load(std::memory_order_relaxed));
    if (ServerStats::aoi_edge_flap.load(std::memory_order_relaxed) > 0)
        ctr("lunaserver_aoi_edge_flap_10s",
            "ENTER within 10s after a delivered LEAVE for the same pair. Unit: events.",
            ServerStats::aoi_edge_flap.load(std::memory_order_relaxed));
    if (ServerStats::aoi_leave_pending.load(std::memory_order_relaxed) >= 0) {
        os << "# HELP lunaserver_aoi_leave_pending LEAVE events not yet accepted by the gateway. Unit: events.\n"
              "# TYPE lunaserver_aoi_leave_pending gauge\n"
           << "lunaserver_aoi_leave_pending "
           << ServerStats::aoi_leave_pending.load(std::memory_order_relaxed) << "\n";
        const int64_t age_p50 = ServerStats::aoi_leave_age_p50_ms.load(std::memory_order_relaxed);
        const int64_t age_max = ServerStats::aoi_leave_age_max_ms.load(std::memory_order_relaxed);
        if (age_p50 >= 0 && age_max >= 0) {
            os << "# HELP lunaserver_aoi_leave_pending_age_ms Age of undelivered LEAVE. Unit: milliseconds.\n"
                  "# TYPE lunaserver_aoi_leave_pending_age_ms gauge\n"
               << "lunaserver_aoi_leave_pending_age_ms{quantile=\"0.5\"} " << age_p50 << "\n"
               << "lunaserver_aoi_leave_pending_age_ms{quantile=\"0.95\"} "
               << ServerStats::aoi_leave_age_p95_ms.load(std::memory_order_relaxed) << "\n"
               << "lunaserver_aoi_leave_pending_age_ms{quantile=\"0.99\"} "
               << ServerStats::aoi_leave_age_p99_ms.load(std::memory_order_relaxed) << "\n"
               << "lunaserver_aoi_leave_pending_age_ms{quantile=\"1\"} " << age_max << "\n";
        }
    }
    const int64_t vis_p50 = ServerStats::aoi_visible_p50.load(std::memory_order_relaxed);
    const int64_t vis_max = ServerStats::aoi_visible_max.load(std::memory_order_relaxed);
    if (vis_p50 >= 0 && vis_max >= 0) {
        os << "# HELP lunaserver_aoi_visible_count Notified entities that are not pending LEAVE. Unit: entities.\n"
              "# TYPE lunaserver_aoi_visible_count gauge\n"
           << "lunaserver_aoi_visible_count{quantile=\"0.5\"} " << vis_p50 << "\n"
           << "lunaserver_aoi_visible_count{quantile=\"0.95\"} "
           << ServerStats::aoi_visible_p95.load(std::memory_order_relaxed) << "\n"
           << "lunaserver_aoi_visible_count{quantile=\"0.99\"} "
           << ServerStats::aoi_visible_p99.load(std::memory_order_relaxed) << "\n"
           << "lunaserver_aoi_visible_count{quantile=\"1\"} " << vis_max << "\n";
    }
    {
        static uint64_t prev_enter = 0;
        static uint64_t prev_leave = 0;
        static int64_t prev_ms = 0;
        static bool have_rate = false;
        const uint64_t enter_now = ServerStats::aoi_sub_enter.load(std::memory_order_relaxed);
        const uint64_t leave_now = ServerStats::aoi_sub_leave.load(std::memory_order_relaxed);
        const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count();
        if (have_rate && now_ms > prev_ms) {
            const double dt = static_cast<double>(now_ms - prev_ms) / 1000.0;
            if (dt > 0 && enter_now > 0) {
                os << "# HELP lunaserver_aoi_sub_enter_per_sec ENTER events since the previous scrape. Unit: events per second.\n"
                      "# TYPE lunaserver_aoi_sub_enter_per_sec gauge\n"
                   << "lunaserver_aoi_sub_enter_per_sec "
                   << (static_cast<double>(enter_now - prev_enter) / dt) << "\n";
            }
            if (dt > 0 && leave_now > 0) {
                os << "# HELP lunaserver_aoi_sub_leave_per_sec LEAVE events since the previous scrape. Unit: events per second.\n"
                      "# TYPE lunaserver_aoi_sub_leave_per_sec gauge\n"
                   << "lunaserver_aoi_sub_leave_per_sec "
                   << (static_cast<double>(leave_now - prev_leave) / dt) << "\n";
            }
        }
        if (enter_now > 0 || leave_now > 0) {
            prev_enter = enter_now;
            prev_leave = leave_now;
            prev_ms = now_ms;
            have_rate = true;
        }
    }
    ctr("lunaserver_aoi_move_events_total", "AOI MOVE events emitted.",
        ServerStats::aoi_move_events.load(std::memory_order_relaxed));
    ctr("lunaserver_aoi_move_rate_limited_total",
        "AOI MOVE skipped because the watcher was updated inside the distance interval.",
        ServerStats::aoi_move_rate_limited.load(std::memory_order_relaxed));
    if (ServerStats::aoi_stationary_skip.load(std::memory_order_relaxed) > 0)
        ctr("lunaserver_aoi_stationary_skip_total",
            "MOVE accepted for the mover but not broadcast because x,z did not change.",
            ServerStats::aoi_stationary_skip.load(std::memory_order_relaxed));
    if (ServerStats::aoi_keyframe.load(std::memory_order_relaxed) > 0)
        ctr("lunaserver_aoi_keyframe_total",
            "MOVE broadcast because silence reached the hard cap before the layer interval.",
            ServerStats::aoi_keyframe.load(std::memory_order_relaxed));
    {
        static const char *kReasons[] = {"first",    "vel_changed",  "drifted",
                                         "keyframe", "arrival_stop", "interval"};
        os << "# HELP lunaserver_aoi_move_emit_reason_total Why AllowMoveAoi allowed a position emit. Unit: events.\n"
              "# TYPE lunaserver_aoi_move_emit_reason_total counter\n";
        for (int i = 0; i < 6; ++i) {
            os << "lunaserver_aoi_move_emit_reason_total{reason=\"" << kReasons[i] << "\"} "
               << ServerStats::aoi_move_emit_reason[i].load(std::memory_order_relaxed) << "\n";
        }
    }
    ctr("lunaserver_aoi_move_capped_total",
        "AOI MOVE entities left in the coalesce slot because the frame cap was full.",
        ServerStats::aoi_move_capped.load(std::memory_order_relaxed));
    ctr("lunaserver_aoi_move_buffer_hold_total",
        "AOI MOVE flushes deferred because the connection send buffer was over 64KB.",
        ServerStats::aoi_move_buffer_hold.load(std::memory_order_relaxed));
    ctr("lunaserver_aoi_move_budget_defer_total",
        "AOI MOVE flushes deferred because the connection exceeded its share of the egress budget.",
        ServerStats::aoi_move_budget_defer.load(std::memory_order_relaxed));
    ctr("lunaserver_aoi_move_overwritten_total",
        "Queued AOI MOVE frames replaced by a newer frame before write.",
        ServerStats::aoi_move_overwritten.load(std::memory_order_relaxed));
    if (ServerStats::aoi_move_force_picks.load(std::memory_order_relaxed) > 0) {
        ctr("lunaserver_aoi_move_force_picks_total",
            "Picks that included an entity past its silence cap. Unit: picks.",
            ServerStats::aoi_move_force_picks.load(std::memory_order_relaxed));
        ctr("lunaserver_aoi_move_force_bytes_total", "Payload bytes in those picks. Unit: bytes.",
            ServerStats::aoi_move_force_bytes.load(std::memory_order_relaxed));
    }
    if (ServerStats::aoi_move_frames.load(std::memory_order_relaxed) > 0) {
        ctr("lunaserver_aoi_move_frames_total", "Position frames confirmed written. Unit: frames.",
            ServerStats::aoi_move_frames.load(std::memory_order_relaxed));
        ctr("lunaserver_aoi_move_frame_events_total",
            "Entities in those frames. Divide by frames for the average. Unit: entities.",
            ServerStats::aoi_move_frame_events.load(std::memory_order_relaxed));
    }
    if (ServerStats::gateway_read_pause.load(std::memory_order_relaxed) > 0) {
        ctr("lunaserver_gateway_read_pause_total",
            "Times a connection paused reads because its reply queue was high.",
            ServerStats::gateway_read_pause.load(std::memory_order_relaxed));
        ctr("lunaserver_gateway_read_pause_ms_total",
            "Milliseconds those pauses lasted. Unit: milliseconds.",
            ServerStats::gateway_read_pause_ms.load(std::memory_order_relaxed));
    }
    if (ServerStats::gateway_busy_replies.load(std::memory_order_relaxed) > 0)
        ctr("lunaserver_gateway_busy_replies_total",
            "BUSY replies while the downstream RPC queue was full.",
            ServerStats::gateway_busy_replies.load(std::memory_order_relaxed));
    if (ServerStats::gateway_onmessage_n.load(std::memory_order_relaxed) > 0) {
        ctr("lunaserver_gateway_onmessage_us_total", "Time spent in OnMessage. Unit: microseconds.",
            ServerStats::gateway_onmessage_us.load(std::memory_order_relaxed));
        ctr("lunaserver_gateway_onmessage_total", "OnMessage calls.",
            ServerStats::gateway_onmessage_n.load(std::memory_order_relaxed));
        ctr("lunaserver_gateway_batch_frames_total", "Frames observed in those calls.",
            ServerStats::gateway_batch_frames.load(std::memory_order_relaxed));
    }
    if (ServerStats::aoi_move_batch_hold.load(std::memory_order_relaxed) > 0)
        ctr("lunaserver_aoi_move_batch_hold_total",
            "Position frames held back to accumulate more entities. Unit: frames.",
            ServerStats::aoi_move_batch_hold.load(std::memory_order_relaxed));
    if (ServerStats::aoi_move_budget_over_bytes.load(std::memory_order_relaxed) > 0)
        ctr("lunaserver_aoi_move_budget_over_bytes_total",
            "Bytes charged above the per-connection budget window. Unit: bytes.",
            ServerStats::aoi_move_budget_over_bytes.load(std::memory_order_relaxed));
    if (ServerStats::aoi_move_slow_degrade.load(std::memory_order_relaxed) > 0)
        ctr("lunaserver_aoi_slow_degrade_total", "Slow clients moved to the reduced send rate.",
            ServerStats::aoi_move_slow_degrade.load(std::memory_order_relaxed));
    if (ServerStats::aoi_move_slow_clear.load(std::memory_order_relaxed) > 0)
        ctr("lunaserver_aoi_slow_clear_total", "Slow client coalesce slots cleared.",
            ServerStats::aoi_move_slow_clear.load(std::memory_order_relaxed));
    if (ServerStats::aoi_move_slow_close.load(std::memory_order_relaxed) > 0)
        ctr("lunaserver_aoi_slow_close_total",
            "Connections closed because nothing could be written.",
            ServerStats::aoi_move_slow_close.load(std::memory_order_relaxed));
    if (ServerStats::aoi_move_snapshot_resync.load(std::memory_order_relaxed) > 0)
        ctr("lunaserver_aoi_snapshot_resync_total",
            "Full position snapshots sent after a slot clear.",
            ServerStats::aoi_move_snapshot_resync.load(std::memory_order_relaxed));
    if (ServerStats::gateway_rate_drop_frames.load(std::memory_order_relaxed) > 0)
        ctr("lunaserver_gateway_rate_drop_frames_total",
            "Inbound frames dropped by the per-connection rate limit.",
            ServerStats::gateway_rate_drop_frames.load(std::memory_order_relaxed));
    if (ServerStats::gateway_rate_close.load(std::memory_order_relaxed) > 0)
        ctr("lunaserver_gateway_rate_close_total",
            "Connections closed after sustained rate limiting.",
            ServerStats::gateway_rate_close.load(std::memory_order_relaxed));
    if (ServerStats::tcp_read_wakeups.load(std::memory_order_relaxed) > 0) {
        ctr("lunaserver_tcp_read_syscalls_total", "read system calls on game connections.",
            ServerStats::tcp_read_syscalls.load(std::memory_order_relaxed));
        ctr("lunaserver_tcp_read_wakeups_total", "Read wakeups on game connections.",
            ServerStats::tcp_read_wakeups.load(std::memory_order_relaxed));
        ctr("lunaserver_tcp_read_wake_bytes_total",
            "Bytes read from game connections. Unit: bytes.",
            ServerStats::tcp_read_wake_bytes.load(std::memory_order_relaxed));
    }
    os << "# HELP lunaserver_aoi_move_pending_oldest_ms Milliseconds the oldest entity position has been waiting in the coalesce slot. Zero when nothing is waiting.\n"
          "# TYPE lunaserver_aoi_move_pending_oldest_ms gauge\n"
          "lunaserver_aoi_move_pending_oldest_ms "
       << ServerStats::aoi_move_pending_oldest_ms.load(std::memory_order_relaxed) << "\n";
    os << "# HELP lunaserver_aoi_move_entity_max_silence_ms Current wait of the oldest entity position that has not been written yet. Zero when nothing is waiting.\n"
          "# TYPE lunaserver_aoi_move_entity_max_silence_ms gauge\n"
          "lunaserver_aoi_move_entity_max_silence_ms "
       << ServerStats::aoi_move_entity_max_silence_ms.load(std::memory_order_relaxed) << "\n";
    if (ServerStats::aoi_move_repicked_samples.load(std::memory_order_relaxed) > 0) {
        os << "# HELP lunaserver_aoi_move_repicked_unwritten Entities in the latest pick that were selected before and still not written. Unit: entities.\n"
              "# TYPE lunaserver_aoi_move_repicked_unwritten gauge\n"
              "lunaserver_aoi_move_repicked_unwritten "
           << ServerStats::aoi_move_repicked_unwritten.load(std::memory_order_relaxed) << "\n";
    }
    ctr("lunaserver_aoi_move_park_replaced_total",
        "Parked MOVE frames replaced before the bytes entered the kernel.",
        ServerStats::aoi_move_park_replaced.load(std::memory_order_relaxed));
    ctr("lunaserver_aoi_move_park_written_total",
        "Parked MOVE frames whose bytes were written into the kernel.",
        ServerStats::aoi_move_park_written.load(std::memory_order_relaxed));
    ctr("lunaserver_aoi_move_commit_callbacks_total",
        "Write-confirm callbacks delivered to the coalesce slot.",
        ServerStats::aoi_move_commit_callbacks.load(std::memory_order_relaxed));
}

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

}  // namespace

void OpsMetrics::AppendPrometheusRuntimeMisc(std::ostringstream &os) const {
    auto ctr = [&](const char *name, const char *help, uint64_t v) {
        os << "# HELP " << name << " " << help << "\n# TYPE " << name << " counter\n"
           << name << " " << v << "\n\n";
    };
    auto gauge = [&](const char *name, const char *help, int64_t v) {
        os << "# HELP " << name << " " << help << "\n# TYPE " << name << " gauge\n"
           << name << " " << v << "\n\n";
    };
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
    ctr("lunaserver_tcp_eagain_total", "TCP writes that returned EAGAIN or EWOULDBLOCK.",
        ServerStats::tcp_eagain.load(std::memory_order_relaxed));
    ctr("lunaserver_tcp_write_error_total", "TCP writes that failed and closed the connection.",
        ServerStats::tcp_write_error.load(std::memory_order_relaxed));
    gauge("lunaserver_tcp_conn_sendq_max_bytes",
          "Largest single-connection kernel send queue observed since process start.",
          static_cast<int64_t>(ServerStats::tcp_conn_sendq_max.load(std::memory_order_relaxed)));
    ctr("lunaserver_login_stage_reject_auth_total", "Auth stage admission rejects.",
        ServerStats::login_stage_reject_auth.load(std::memory_order_relaxed));
    ctr("lunaserver_session_grace_expire_total", "Disconnected sessions past grace.",
        ServerStats::session_grace_expire.load(std::memory_order_relaxed));
    ctr("lunaserver_player_transfer_abort_total", "Player transfers rolled back after TTL.",
        ServerStats::player_transfer_abort.load(std::memory_order_relaxed));
    ctr("lunaserver_route_apply_rejected_total", "Gateway route updates dropped as stale.",
        ServerStats::route_apply_rejected.load(std::memory_order_relaxed));
    ctr("lunaserver_session_replace_total", "Connections notified for session replace.",
        ServerStats::session_replace_count.load(std::memory_order_relaxed));
    ctr("lunaserver_session_replace_notify_failed_total", "Session replace notify had no frame.",
        ServerStats::session_replace_notify_failed.load(std::memory_order_relaxed));
    ctr("lunaserver_redis_lua_errors_total", "Redis Lua EVAL returned an error.",
        ServerStats::redis_lua_errors.load(std::memory_order_relaxed));
    os << "# HELP lunaserver_friend_request_total Friend apply results.\n"
          "# TYPE lunaserver_friend_request_total counter\n";
    os << "lunaserver_friend_request_total{result=\"ok\"} "
       << ServerStats::friend_request_ok.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_friend_request_total{result=\"denied\"} "
       << ServerStats::friend_request_denied.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_friend_request_total{result=\"error\"} "
       << ServerStats::friend_request_error.load(std::memory_order_relaxed) << "\n";
    ctr("lunaserver_friend_accept_total", "Friend accepts that committed.",
        ServerStats::friend_accept_total.load(std::memory_order_relaxed));
    ctr("lunaserver_friend_delete_total", "Friend deletes that committed.",
        ServerStats::friend_delete_total.load(std::memory_order_relaxed));
    ctr("lunaserver_friend_block_total", "Friend blocks that committed.",
        ServerStats::friend_block_total.load(std::memory_order_relaxed));
    ctr("lunaserver_friend_gamedb_error_total", "Friend GameDB calls that failed.",
        ServerStats::friend_gamedb_error.load(std::memory_order_relaxed));
    ctr("lunaserver_friend_transaction_conflict_total",
        "Friend ops that hit ERR_RELATION_CONFLICT.",
        ServerStats::friend_transaction_conflict.load(std::memory_order_relaxed));
    ctr("lunaserver_friend_replay_append_fail_total", "Reliable friend push could not be stored.",
        ServerStats::friend_replay_append_fail.load(std::memory_order_relaxed));
    ctr("lunaserver_friend_cache_hit_total", "Friend id cache hits.",
        ServerStats::friend_cache_hit.load(std::memory_order_relaxed));
    ctr("lunaserver_friend_cache_miss_total", "Friend id cache misses.",
        ServerStats::friend_cache_miss.load(std::memory_order_relaxed));
    ctr("lunaserver_friend_block_gate_cache_hit_total", "Whisper block cache hits.",
        ServerStats::friend_block_gate_cache_hit.load(std::memory_order_relaxed));
    ctr("lunaserver_friend_block_gate_cache_miss_total", "Whisper block cache misses.",
        ServerStats::friend_block_gate_cache_miss.load(std::memory_order_relaxed));
    ctr("lunaserver_friend_block_gate_degraded_total",
        "Whisper allowed because the block cache was down.",
        ServerStats::friend_block_gate_degraded.load(std::memory_order_relaxed));
    ctr("lunaserver_friend_presence_queue_drop_total",
        "Presence updates dropped because the queue was full.",
        ServerStats::friend_presence_queue_drop.load(std::memory_order_relaxed));
    ctr("lunaserver_friend_presence_coalesced_total", "Presence updates merged inside the window.",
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
    ctr("lunaserver_db_pool_exhausted_total", "MySQL pool wait timed out with no connection.",
        ServerStats::db_pool_exhausted.load(std::memory_order_relaxed));
    AppendDbWaitHistogram(os);
    if (g_map_entity_count)
        ServerStats::map_entities.store(g_map_entity_count(), std::memory_order_relaxed);
    gauge("lunaserver_map_entities", "Entities currently placed on map instances in this process.",
          ServerStats::map_entities.load(std::memory_order_relaxed));
    gauge("lunaserver_redis_pool_active", "Redis connections currently checked out.",
          ServerStats::redis_pool_active.load(std::memory_order_relaxed));
    gauge("lunaserver_redis_pool_free", "Redis connections sitting idle in the pool.",
          ServerStats::redis_pool_free.load(std::memory_order_relaxed));
    ctr("lunaserver_redis_acquire_timeout_total", "Redis pool borrows that gave up waiting.",
        ServerStats::redis_acquire_timeout.load(std::memory_order_relaxed));
    AppendRedisWaitHistogram(os);
    ctr("lunaserver_session_fence_reject_total",
        "Acquire/validate calls rejected because the session token did not match.",
        ServerStats::session_fence_reject.load(std::memory_order_relaxed));
    AppendSessionAcquireHistogram(os);
    ctr("lunaserver_gamedb_idempotent_hit_total",
        "Asset mutations that reused an existing idempotency row.",
        ServerStats::gamedb_idempotent_hit.load(std::memory_order_relaxed));
    gauge("lunaserver_mysql_pool_in_use", "MySQL connections currently checked out.",
          ServerStats::mysql_pool_in_use.load(std::memory_order_relaxed));
    gauge("lunaserver_mysql_pool_idle", "MySQL connections sitting idle in the pool.",
          ServerStats::mysql_pool_idle.load(std::memory_order_relaxed));
    if (g_reply_stage_prom)
        os << g_reply_stage_prom();
    if (g_control_outbox_prom)
        os << g_control_outbox_prom();
}
