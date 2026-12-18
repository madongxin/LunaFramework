/** 运维计数及连接、会话、推送指标。各分组仍按原有顺序写入同一个输出流。 */
#include "OpsMetrics.h"
#include "GroupedPushTiming.h"
#include "CombatMetrics.h"
#include "AoiVelocityMetrics.h"
#include "SafeWriteMetrics.h"
#include "AoiPublishMetrics.h"
#include "DispatchTiming.h"
#include "OpsMetricText.h"
#include "ServerStats.h"
#include "SendPressure.h"
#include "AoiLeaveReason.h"
#include "PushAdmit.h"

#include <mutex>
#include <unordered_map>

using ops_metric_text::Counter;
using ops_metric_text::Gauge;

namespace {
std::mutex g_err_mu;
std::unordered_map<std::string, uint64_t> g_err_counts;

}  // namespace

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


void OpsMetrics::AppendConnections(std::ostringstream &os) const {
    Counter(os, "lunaserver_tcp_connect_total", "Accepted TCP connections.",
        tcp_connect_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_tcp_disconnect_total", "TCP disconnects.",
        tcp_disconnect_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_tcp_illegal_frame_total", "Invalid protocol frames.",
        illegal_frame_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_login_ok_total", "Login successes.", login_ok_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_login_fail_total", "Login failures.",
        login_fail_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_reconnect_ok_total", "Reconnect successes.",
        reconnect_ok_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_reconnect_fail_total", "Reconnect failures.",
        reconnect_fail_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_register_ok_total", "Register successes.",
        register_ok_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_register_fail_total", "Register failures.",
        register_fail_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_fence_reject_total", "Session fence rejects.",
        fence_reject_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_drain_reject_total", "Rejected while draining.",
        drain_reject_.load(std::memory_order_relaxed));
}

void OpsMetrics::AppendReliablePush(std::ostringstream &os) const {
    Counter(os, "lunaserver_push_accepted_total", "Push accepted.",
        push_accepted_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_push_rejected_total", "Push rejected.",
        push_rejected_.load(std::memory_order_relaxed));
    os << "# HELP lunaserver_reliable_push_reject_total Reliable AOI/push rejects by reason.\n"
          "# TYPE lunaserver_reliable_push_reject_total counter\n";
    for (int reason = 1; reason <= 10; ++reason) {
        os << "lunaserver_reliable_push_reject_total{reason=\""
           << PushAdmitReasonName(static_cast<PushAdmitReason>(reason)) << "\"} "
           << reliable_push_reject_[reason].load(std::memory_order_relaxed) << "\n";
    }
    os << "\n";
    Counter(os, "lunaserver_push_ack_ok_total", "Reliable push ACK ok.",
        push_ack_ok_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_push_ack_duplicate_total", "Reliable push ACK duplicate.",
        push_ack_duplicate_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_push_ack_ahead_rejected_total", "Reliable push ACK ahead of server_seq.",
        push_ack_ahead_rejected_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_push_ack_stale_rejected_total", "Reliable push ACK behind last_ack.",
        push_ack_stale_rejected_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_push_ack_gap_total",
        "Reliable push ACK rejected because a seq is missing inside the replay window.",
        push_ack_gap_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_push_send_deferred_total",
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
    Counter(os, "lunaserver_reliable_resend_total",
        "Reliable frames written after an earlier send failure.",
        reliable_resend_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_reliable_outbox_overflow_total",
        "Connections closed because the reliable outbox exceeded its cap.",
        reliable_outbox_overflow_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_reliable_send_fail_buf_bytes_sum",
        "Sum of output-buffer bytes when a reliable send failed. Divide by the count.",
        reliable_send_fail_bytes_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_reliable_send_fail_buf_count",
        "Reliable send failures that recorded an output-buffer size.",
        reliable_send_fail_count_.load(std::memory_order_relaxed));
    Gauge(os, "lunaserver_reliable_outbox_peak", "Peak reliable frames waiting on one connection.",
          reliable_outbox_peak_.load(std::memory_order_relaxed));
    Gauge(os, "lunaserver_reliable_outbox_current",
          "Reliable frames waiting on the connection last updated.",
          reliable_outbox_current_.load(std::memory_order_relaxed));
}

void OpsMetrics::AppendReplies(std::ostringstream &os) const {
    os << "# HELP lunaserver_slow_reply_total Heartbeat or PushAck replies that took at least 500ms to write.\n"
          "# TYPE lunaserver_slow_reply_total counter\n";
    os << "lunaserver_slow_reply_total{kind=\"heartbeat\"} "
       << slow_reply_heartbeat_.load(std::memory_order_relaxed) << "\n";
    os << "lunaserver_slow_reply_total{kind=\"push_ack\"} "
       << slow_reply_push_ack_.load(std::memory_order_relaxed) << "\n\n";
    Counter(os, "lunaserver_identity_mismatch_total", "Client player_id mismatch vs trusted binding.",
        identity_mismatch_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_queue_overload_total", "PlayerSerialQueue TryPost rejected.",
        queue_overload_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_command_forbidden_total", "Client command policy rejects.",
        command_forbidden_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_hello_ok_total", "ClientHello successes.",
        hello_ok_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_hello_fail_total", "ClientHello failures.",
        hello_fail_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_heartbeat_ok_total", "Heartbeat successes.",
        heartbeat_ok_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_heartbeat_limited_total", "Heartbeat rate-limited.",
        heartbeat_limited_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_heartbeat_soft_drop_total",
        "Heartbeat reply soft-dropped (send_buf high water; TCP kept).",
        heartbeat_soft_drop_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_reply_generated_total",
        "Heartbeat and RPC replies the gateway tried to send. Cumulative.",
        reply_generated_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_reply_queue_accepted_total",
        "Replies accepted into the connection send buffer or written immediately. Not kernel-complete.",
        reply_queue_accepted_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_reply_soft_drop_total",
        "RPC/auth reply soft-dropped instead of closing TCP for backpressure.",
        reply_soft_drop_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_idle_timeout_total", "TCP idle timeout closes (bound connections).",
        idle_timeout_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_unbound_timeout_total",
        "TCP closes for connections that never bound a player (hello/login churn).",
        unbound_timeout_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_conn_rate_limited_total", "Per-IP connect rate rejects.",
        conn_rate_limited_.load(std::memory_order_relaxed));
    {
        std::lock_guard<std::mutex> lk(g_err_mu);
        os << "# HELP lunaserver_error_code_total Public error_code responses.\n"
              "# TYPE lunaserver_error_code_total counter\n";
        for (const auto &kv : g_err_counts)
            os << "lunaserver_error_code_total{code=\"" << kv.first << "\"} " << kv.second << "\n";
        os << "\n";
    }
}

void OpsMetrics::AppendOnlineAndQueues(std::ostringstream &os) const {
    Gauge(os, "lunaserver_online_players", "Bound unique players on this Gateway.",
          online_players_.load(std::memory_order_relaxed));
    Gauge(os, "lunaserver_session_online_players",
          "Redis Session ONLINE set size (meaningful on role=session).",
          session_online_players_.load(std::memory_order_relaxed));
    Gauge(os, "lunaserver_line_occupancy_total", "Sum of map:occ SCARD across LINE instances.",
          line_occupancy_total_.load(std::memory_order_relaxed));
    Gauge(os, "lunaserver_ghost_occupancy",
          "max(0, line_occupancy_total - session_online); softcap ghosts.",
          ghost_occupancy_.load(std::memory_order_relaxed));
    Gauge(os, "lunaserver_aoi_push_backlog",
          "AOI batches still queued, not yet taken by the worker. Instantaneous.",
          aoi_push_backlog_.load(std::memory_order_relaxed));
    Gauge(os, "lunaserver_aoi_worker_inflight",
          "AOI batches taken by the worker and not yet finished publishing. Instantaneous.",
          aoi_worker_inflight_.load(std::memory_order_relaxed));
    Gauge(os, "lunaserver_aoi_batch_oldest_age_ms",
          "Age of the oldest AOI batch when the worker last took the queue. Milliseconds.",
          aoi_batch_oldest_age_ms_.load(std::memory_order_relaxed));
    if (aoi_worker_threads_.load(std::memory_order_relaxed) >= 0) {
        Gauge(os, "lunaserver_aoi_worker_threads", "AOI publish lane threads in this process.",
              aoi_worker_threads_.load(std::memory_order_relaxed));
    }
    if (brpc_worker_threads_.load(std::memory_order_relaxed) >= 0) {
        Gauge(os, "lunaserver_brpc_worker_threads", "bthread workers after brpc Server::Start.",
              brpc_worker_threads_.load(std::memory_order_relaxed));
    }
    Counter(os, "lunaserver_aoi_move_shed_total",
        "AOI MOVE events dropped because the publish queue exceeded its cap. Cumulative events.",
        aoi_move_shed_.load(std::memory_order_relaxed));
    send_pressure::Export(os);
    Counter(os, "lunaserver_combat_skill_requests_total",
            "Player skill requests entering GameLogic.",
            combat_metrics::skill_requests.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_combat_skill_success_total",
            "Successful player skill responses, including misses.",
            combat_metrics::skill_success.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_combat_skill_rejected_total",
            "Player skill requests rejected by GameLogic.",
            combat_metrics::skill_rejected.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_combat_skill_damage_events_total",
            "Immediate damage events from successful player skills.",
            combat_metrics::skill_damage_events.load(std::memory_order_relaxed));
    dispatch_timing::Export(os);
    grouped_push::Export(os);
    combat_metrics::ExportBuff(os);
    Counter(os, "lunaserver_aoi_velocity_start_total", "Velocity triggers from rest.",
            aoi_velocity::start.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_velocity_speed_total", "Velocity triggers with speed change above 0.05 m/s.",
            aoi_velocity::speed.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_velocity_turn_total", "Velocity triggers at stable speed outside the small turn envelope.",
            aoi_velocity::turn.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_velocity_protected_turn_total", "Small turns protected by distance, time, prediction or keyframe.",
            aoi_velocity::protected_turn.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_velocity_candidate_total", "Small distant turns eligible for deferral including shadow mode.",
            aoi_velocity::candidate.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_velocity_deferred_total", "Small turns actually deferred by the experiment.",
            aoi_velocity::deferred.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_safe_write_throttle_total", "Logic saves from deferred movement.",
            safe_write::throttle.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_safe_write_force_total", "Logic saves via force including map snapshots.",
            safe_write::force.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_safe_write_logout_total", "Logic saves on logout.",
            safe_write::logout.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_safe_write_leave_total", "Logic saves on map leave.",
            safe_write::leave.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_safe_write_other_total", "Other logic saves including drain callbacks.",
            safe_write::other.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_safe_write_ok_total", "Logic saves acknowledged by GameDB.",
            safe_write::ok.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_safe_write_skipped_total", "Logic saves skipped by GameDB.",
            safe_write::skipped.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_safe_write_failed_total", "Logic saves without positive acknowledgement excluding skips.",
            safe_write::failed.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_safe_write_sql_ok_total", "GameDB position upserts returning success.",
            safe_write::sql_ok.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_safe_write_sql_failed_total", "GameDB position upserts returning failure.",
            safe_write::sql_failed.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_safe_write_stationary_skipped_total",
            "Non-force safe position updates skipped because coordinates had not changed since last DB persist.",
            safe_write::stationary_skipped.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_publish_move_input_total", "MOVE events entering a lane including released holds.",
            aoi_publish::move_input.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_publish_merged_total", "MOVE events subsumed at ingress.",
            aoi_publish::merged.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_publish_sampled_out_total", "MOVE events subsumed during publication.",
            aoi_publish::sampled_out.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_publish_suppressed_total", "Events blocked by recipient gate.",
            aoi_publish::suppressed.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_publish_drains_total", "Nonempty lane drains.",
            aoi_publish::drains.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_publish_pressure_total", "Pure MOVE drains at threshold before deadline.",
            aoi_publish::pressure.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_publish_oldest_ms_total", "Sum of oldest batch age per drain in ms.",
            aoi_publish::oldest_ms.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_publish_worker_us_total", "Total drain work including grouped push in us.",
            aoi_publish::worker_us.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_publish_push_calls_total", "Grouped push invocations.",
            aoi_publish::push_calls.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_publish_push_us_total", "Wall time inside grouped push in us.",
            aoi_publish::push_us.load(std::memory_order_relaxed));
    combat_metrics::ExportTiming(os);
    Counter(os, "lunaserver_combat_cast_recipients_total",
            "Intended cast recipients after visibility filtering, before delivery.",
            combat_metrics::cast_recipients.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_combat_damage_recipients_total",
            "Intended damage recipients before delivery.",
            combat_metrics::damage_recipients.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_combat_ticks_total",
            "CombatWorld tick calls.",
            combat_metrics::ticks.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_combat_tick_microseconds_total",
            "CombatWorld tick time in microseconds excluding push and persistence.",
            combat_metrics::tick_microseconds.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_safe_pos_deferred_total",
        "Last-safe flushes posted off the map mailbox. Cumulative.",
        safe_pos_deferred_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_safe_pos_defer_fail_total",
        "Last-safe flushes left dirty because the offload queue was full. Cumulative.",
        safe_pos_defer_fail_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_move_overloaded_total",
        "Move dispatches rejected with ERR_OVERLOADED before HandleMove. Cumulative.",
        move_overloaded_.load(std::memory_order_relaxed));
}

void OpsMetrics::AppendPushBatch(std::ostringstream &os) const {
    Counter(os, "lunaserver_pushbatch_total",
        "Synchronous Gateway PushBatch calls from GameLogic. Cumulative.",
        pushbatch_total_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_pushbatch_ms_sum", "Sum of PushBatch call durations. Cumulative milliseconds.",
        pushbatch_ms_sum_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_pushbatch_slow_total", "PushBatch calls that took at least 200ms. Cumulative.",
        pushbatch_slow_.load(std::memory_order_relaxed));
    Gauge(os,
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
}

void OpsMetrics::AppendGatewayTraffic(std::ostringstream &os) const {
    Gauge(os, "lunaserver_gateway_tcp_connections", "Current game TCP sockets (including pre-auth).",
          gateway_tcp_connections_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_gateway_rx_bytes_total", "Game TCP bytes received (client → Gateway).",
        gateway_rx_bytes_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_gateway_tx_bytes_total", "Game TCP bytes sent (Gateway → client).",
        gateway_tx_bytes_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_gateway_rx_frames_total", "Game TCP frames received.",
        gateway_rx_frames_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_gateway_tx_frames_total", "Game TCP frames sent.",
        gateway_tx_frames_.load(std::memory_order_relaxed));
    Gauge(os, "lunaserver_outbox_backlog", "Unpublished outbox rows (GameDB).",
          outbox_backlog_.load(std::memory_order_relaxed));
    Gauge(os, "lunaserver_mailbox_pending", "PlayerSerialQueue pending_global.",
          mailbox_pending_.load(std::memory_order_relaxed));
    Gauge(os, "lunaserver_rpc_offload_pending", "Gateway EnterMap offload queue depth.",
          rpc_offload_pending_.load(std::memory_order_relaxed));
    Gauge(os, "lunaserver_rpc_offload_fast_pending", "Gateway Login/Reconnect fast-queue depth.",
          rpc_offload_fast_pending_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_placement_recover_ok_total", "Placement auto recover success.",
        placement_recover_ok_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_placement_recover_fail_total", "Placement auto recover failure.",
        placement_recover_fail_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_gamedb_unknown_result_total", "GameDB write unknown-result outcomes.",
        gamedb_unknown_result_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_logic_discover_not_ready_total",
        "GameLogic discover skipped (registry not ready).",
        logic_discover_not_ready_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_logic_discover_fail_total", "GameLogic discover RPC/IO failed (snapshot kept).",
        logic_discover_fail_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_logic_discover_empty_total",
        "GameLogic discover succeeded with zero instances.",
        logic_discover_empty_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_logic_discover_ok_total", "GameLogic discover succeeded nonempty.",
        logic_discover_ok_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_disconnect_accepted_total", "Disconnect mark accepted (queue or rpc).",
        disconnect_accepted_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_disconnect_dropped_total", "Disconnect mark dropped after fallback fail.",
        disconnect_dropped_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_disconnect_retried_total", "Disconnect mark rpc fallback after queue full.",
        disconnect_retried_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_disconnect_compensated_total", "Disconnect mark executed by async worker.",
        disconnect_compensated_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_disconnect_failed_total", "Disconnect mark failed.",
        disconnect_failed_.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_kick_gateway_attempt_total", "Session Kick best-effort GatewayKick.",
        kick_gateway_attempt_.load(std::memory_order_relaxed));
}

void OpsMetrics::AppendMovement(std::ostringstream &os) const {
    Counter(os, "lunaserver_move_err_stale_seq_total", "Move or dispatch rejected with ERR_STALE_SEQ.",
        ServerStats::move_err_stale_seq.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_move_speed_clamp_total",
        "Move requests clamped to legal distance instead of ERR_MOVE_TOO_FAST.",
        ServerStats::move_speed_clamp.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_move_walk_slide_total",
        "Move landing cell unwalkable; accepted after sliding onto the walk grid.",
        ServerStats::move_walk_slide.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_candidate_sum", "Sum of AOI candidate counts.",
        ServerStats::aoi_candidate_sum.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_lock_wait_us_sum",
        "Microseconds spent waiting to acquire an AOI instance lock. Does not include time holding the lock.",
        ServerStats::aoi_lock_wait_us_sum.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_lock_hold_us_sum",
        "Microseconds spent holding an AOI instance lock, measured when LockInst's guard is released.",
        ServerStats::aoi_lock_hold_us_sum.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_lock_samples_total",
        "Number of AOI instance lock acquisitions. Wait and hold sums share this count.",
        ServerStats::aoi_lock_samples.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_visible_query_us_sum", "Sum of VisibleIds microseconds.",
        ServerStats::aoi_visible_query_us_sum.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_sub_enter_total", "AOI subscription ENTER events.",
        ServerStats::aoi_sub_enter.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_sub_leave_total", "AOI subscription LEAVE events.",
        ServerStats::aoi_sub_leave.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_leave_retry_expired_total",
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

void OpsMetrics::AppendPrometheusSessionNet(std::ostringstream &os) const {
    AppendConnections(os);
    AppendReliablePush(os);
    AppendReplies(os);
    AppendOnlineAndQueues(os);
    AppendPushBatch(os);
    AppendGatewayTraffic(os);
    AppendMovement(os);
}
