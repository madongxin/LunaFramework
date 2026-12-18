/** AOI 可见性、移动投递与背压指标。只读取现有统计，不参与预算或订阅决策。 */
#include "OpsMetrics.h"
#include "OpsMetricText.h"
#include "NearMoveStats.h"
#include "ServerStats.h"
#include <chrono>

using ops_metric_text::Counter;

namespace {

void AppendVisibility(std::ostringstream &os) {
    if (ServerStats::aoi_cap_evict.load(std::memory_order_relaxed) > 0)
        Counter(os, "lunaserver_aoi_cap_evict_total",
            "Times a visible entity was evicted by the interest cap. Unit: events.",
            ServerStats::aoi_cap_evict.load(std::memory_order_relaxed));
    if (ServerStats::aoi_edge_flap.load(std::memory_order_relaxed) > 0)
        Counter(os, "lunaserver_aoi_edge_flap_10s",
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
}

void AppendMoveDelivery(std::ostringstream &os) {
    Counter(os, "lunaserver_aoi_move_events_total", "AOI MOVE events emitted.",
        ServerStats::aoi_move_events.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_move_rate_limited_total",
        "AOI MOVE skipped because the watcher was updated inside the distance interval.",
        ServerStats::aoi_move_rate_limited.load(std::memory_order_relaxed));
    if (ServerStats::aoi_stationary_skip.load(std::memory_order_relaxed) > 0)
        Counter(os, "lunaserver_aoi_stationary_skip_total",
            "MOVE accepted for the mover but not broadcast because x,z did not change.",
            ServerStats::aoi_stationary_skip.load(std::memory_order_relaxed));
    if (ServerStats::aoi_keyframe.load(std::memory_order_relaxed) > 0)
        Counter(os, "lunaserver_aoi_keyframe_total",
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
    Counter(os, "lunaserver_aoi_near_budget_wait_total",
            "Near entities pending at least 500ms on zero-slot picks.",
            near_move::budget_wait.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_near_slot_wait_total",
            "Near entities pending at least 500ms not chosen on positive-slot picks.",
            near_move::slot_wait.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_near_picked_total",
            "Near entities pending at least 500ms selected before writing.",
            near_move::picked.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_move_pick_age_ms_sum",
            "Total offer-to-pick wait age in ms across picked AOI MOVE entities.",
            near_move::pick_age_ms_sum.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_move_pick_age_count",
            "Number of picked AOI MOVE entities sampled for offer-to-pick wait age.",
            near_move::pick_age_count.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_move_budget_wait_ms_sum",
            "Total computed budget wait ms when AOI MOVE token bucket deferred a pick.",
            near_move::budget_wait_ms_sum.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_move_budget_wait_ms_count",
            "Number of budget-wait deferrals computed by AOI MOVE token bucket.",
            near_move::budget_wait_ms_count.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_near_write_gap_ms_sum",
            "Total write-to-write interval in ms for near-layer AOI MOVE entities.",
            near_move::near_write_gap_ms_sum.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_near_write_gap_count",
            "Count of write-to-write intervals recorded for near-layer AOI MOVE entities.",
            near_move::near_write_gap_count.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_far_write_gap_ms_sum",
            "Total write-to-write interval in ms for far-layer AOI MOVE entities.",
            near_move::far_write_gap_ms_sum.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_far_write_gap_count",
            "Count of write-to-write intervals recorded for far-layer AOI MOVE entities.",
            near_move::far_write_gap_count.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_move_capped_total",
        "AOI MOVE entities left in the coalesce slot because the frame cap was full.",
        ServerStats::aoi_move_capped.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_move_buffer_hold_total",
        "AOI MOVE flushes deferred because the connection send buffer was over 64KB.",
        ServerStats::aoi_move_buffer_hold.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_move_budget_defer_total",
        "AOI MOVE flushes deferred because the connection exceeded its share of the egress budget.",
        ServerStats::aoi_move_budget_defer.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_move_overwritten_total",
        "Queued AOI MOVE frames replaced by a newer frame before write.",
        ServerStats::aoi_move_overwritten.load(std::memory_order_relaxed));
    if (ServerStats::aoi_move_force_picks.load(std::memory_order_relaxed) > 0) {
        Counter(os, "lunaserver_aoi_move_force_picks_total",
            "Picks that included an entity past its silence cap. Unit: picks.",
            ServerStats::aoi_move_force_picks.load(std::memory_order_relaxed));
        Counter(os, "lunaserver_aoi_move_force_bytes_total", "Payload bytes in those picks. Unit: bytes.",
            ServerStats::aoi_move_force_bytes.load(std::memory_order_relaxed));
    }
    if (ServerStats::aoi_move_frames.load(std::memory_order_relaxed) > 0) {
        Counter(os, "lunaserver_aoi_move_frames_total", "Position frames confirmed written. Unit: frames.",
            ServerStats::aoi_move_frames.load(std::memory_order_relaxed));
        Counter(os, "lunaserver_aoi_move_frame_events_total",
            "Entities in those frames. Divide by frames for the average. Unit: entities.",
            ServerStats::aoi_move_frame_events.load(std::memory_order_relaxed));
    }
}

void AppendBackpressure(std::ostringstream &os) {
    if (ServerStats::gateway_read_pause.load(std::memory_order_relaxed) > 0) {
        Counter(os, "lunaserver_gateway_read_pause_total",
            "Times a connection paused reads because its reply queue was high.",
            ServerStats::gateway_read_pause.load(std::memory_order_relaxed));
        Counter(os, "lunaserver_gateway_read_pause_ms_total",
            "Milliseconds those pauses lasted. Unit: milliseconds.",
            ServerStats::gateway_read_pause_ms.load(std::memory_order_relaxed));
    }
    if (ServerStats::gateway_busy_replies.load(std::memory_order_relaxed) > 0)
        Counter(os, "lunaserver_gateway_busy_replies_total",
            "BUSY replies while the downstream RPC queue was full.",
            ServerStats::gateway_busy_replies.load(std::memory_order_relaxed));
    if (ServerStats::gateway_onmessage_n.load(std::memory_order_relaxed) > 0) {
        Counter(os, "lunaserver_gateway_onmessage_us_total", "Time spent in OnMessage. Unit: microseconds.",
            ServerStats::gateway_onmessage_us.load(std::memory_order_relaxed));
        Counter(os, "lunaserver_gateway_onmessage_total", "OnMessage calls.",
            ServerStats::gateway_onmessage_n.load(std::memory_order_relaxed));
        Counter(os, "lunaserver_gateway_batch_frames_total", "Frames observed in those calls.",
            ServerStats::gateway_batch_frames.load(std::memory_order_relaxed));
    }
    if (ServerStats::aoi_move_batch_hold.load(std::memory_order_relaxed) > 0)
        Counter(os, "lunaserver_aoi_move_batch_hold_total",
            "Position frames held back to accumulate more entities. Unit: frames.",
            ServerStats::aoi_move_batch_hold.load(std::memory_order_relaxed));
    if (ServerStats::aoi_move_budget_over_bytes.load(std::memory_order_relaxed) > 0)
        Counter(os, "lunaserver_aoi_move_budget_over_bytes_total",
            "Bytes charged above the per-connection budget window. Unit: bytes.",
            ServerStats::aoi_move_budget_over_bytes.load(std::memory_order_relaxed));
    if (ServerStats::aoi_move_slow_degrade.load(std::memory_order_relaxed) > 0)
        Counter(os, "lunaserver_aoi_slow_degrade_total", "Slow clients moved to the reduced send rate.",
            ServerStats::aoi_move_slow_degrade.load(std::memory_order_relaxed));
    if (ServerStats::aoi_move_slow_clear.load(std::memory_order_relaxed) > 0)
        Counter(os, "lunaserver_aoi_slow_clear_total", "Slow client coalesce slots cleared.",
            ServerStats::aoi_move_slow_clear.load(std::memory_order_relaxed));
    if (ServerStats::aoi_move_slow_close.load(std::memory_order_relaxed) > 0)
        Counter(os, "lunaserver_aoi_slow_close_total",
            "Connections closed because nothing could be written.",
            ServerStats::aoi_move_slow_close.load(std::memory_order_relaxed));
    if (ServerStats::aoi_move_snapshot_resync.load(std::memory_order_relaxed) > 0)
        Counter(os, "lunaserver_aoi_snapshot_resync_total",
            "Full position snapshots sent after a slot clear.",
            ServerStats::aoi_move_snapshot_resync.load(std::memory_order_relaxed));
    if (ServerStats::gateway_rate_drop_frames.load(std::memory_order_relaxed) > 0)
        Counter(os, "lunaserver_gateway_rate_drop_frames_total",
            "Inbound frames dropped by the per-connection rate limit.",
            ServerStats::gateway_rate_drop_frames.load(std::memory_order_relaxed));
    if (ServerStats::gateway_rate_close.load(std::memory_order_relaxed) > 0)
        Counter(os, "lunaserver_gateway_rate_close_total",
            "Connections closed after sustained rate limiting.",
            ServerStats::gateway_rate_close.load(std::memory_order_relaxed));
    if (ServerStats::tcp_read_wakeups.load(std::memory_order_relaxed) > 0) {
        Counter(os, "lunaserver_tcp_read_syscalls_total", "read system calls on game connections.",
            ServerStats::tcp_read_syscalls.load(std::memory_order_relaxed));
        Counter(os, "lunaserver_tcp_read_wakeups_total", "Read wakeups on game connections.",
            ServerStats::tcp_read_wakeups.load(std::memory_order_relaxed));
        Counter(os, "lunaserver_tcp_read_wake_bytes_total",
            "Bytes read from game connections. Unit: bytes.",
            ServerStats::tcp_read_wake_bytes.load(std::memory_order_relaxed));
    }
}

void AppendPendingMoves(std::ostringstream &os) {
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
    Counter(os, "lunaserver_aoi_move_park_replaced_total",
        "Parked MOVE frames replaced before the bytes entered the kernel.",
        ServerStats::aoi_move_park_replaced.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_move_park_written_total",
        "Parked MOVE frames whose bytes were written into the kernel.",
        ServerStats::aoi_move_park_written.load(std::memory_order_relaxed));
    Counter(os, "lunaserver_aoi_move_commit_callbacks_total",
        "Write-confirm callbacks delivered to the coalesce slot.",
        ServerStats::aoi_move_commit_callbacks.load(std::memory_order_relaxed));
}

}  // namespace

void OpsMetrics::AppendPrometheusAoiPush(std::ostringstream &os) const {
    AppendVisibility(os);
    AppendMoveDelivery(os);
    AppendBackpressure(os);
    AppendPendingMoves(os);
}
