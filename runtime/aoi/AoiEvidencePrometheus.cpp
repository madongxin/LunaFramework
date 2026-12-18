/**
 * @file AoiEvidencePrometheus.cpp
 * @brief AoiEvidence 的 Prometheus 文本。计数器仍在 AoiEvidence.cpp。
 */

#include "AoiEvidence.h"
#include "AoiViewerPose.h"
#include "PushBatchEstimate.h"
#include "ReplyTraffic.h"
#include "AoiEvidenceDetail.h"
#include "ServerStats.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

extern std::atomic<uint64_t> g_move_req_ok;
extern std::atomic<uint64_t> g_move_req_stale;
extern std::atomic<uint64_t> g_move_req_too_fast;
extern std::atomic<uint64_t> g_move_req_oob;
extern std::atomic<uint64_t> g_move_req_not_on_map;
extern std::atomic<uint64_t> g_move_req_dup_target;
extern std::atomic<uint64_t> g_move_req_disconnected;
extern std::atomic<uint64_t> g_move_req_other;
extern std::atomic<uint64_t> g_heartbeat_req;
extern std::vector<int64_t> g_move_req_per_conn;
extern std::mutex g_move_req_mu;

namespace aoi_evidence_detail {

void WritePrometheusAcceptCounters(std::ostream &os) {
    reply_traffic::Export(os);
    push_estimate::Export(os);
    aoi_layer_metrics::Export(os);
    os << "# HELP lunaserver_write_fail_total Frames that did not enter the connection send buffer. Unit: events.\n"
          "# TYPE lunaserver_write_fail_total counter\n";
    for (int f = 0; f < static_cast<int>(AoiWriteFrame::Count); ++f) {
        for (int r = 0; r < static_cast<int>(AoiWriteFailReason::Count); ++r) {
            const uint64_t n = g_fail[f][r].load(std::memory_order_relaxed);
            os << "lunaserver_write_fail_total{frame=\""
               << AoiWriteFrameName(static_cast<AoiWriteFrame>(f)) << "\",reason=\""
               << AoiWriteFailReasonName(static_cast<AoiWriteFailReason>(r)) << "\"} " << n << "\n";
        }
    }
    os << "# HELP lunaserver_tx_bytes_by_frame Bytes accepted into the connection, by frame kind. Unit: bytes.\n"
          "# TYPE lunaserver_tx_bytes_by_frame counter\n";
    for (int f = 0; f < static_cast<int>(AoiWriteFrame::Count); ++f) {
        const uint64_t n = g_tx[f].load(std::memory_order_relaxed);
        if (n == 0)
            continue;
        os << "lunaserver_tx_bytes_by_frame{frame=\""
           << AoiWriteFrameName(static_cast<AoiWriteFrame>(f)) << "\"} " << n << "\n";
    }
    os << "# HELP lunaserver_tx_frames_by_frame Frames accepted into the connection, by frame kind. Unit: frames.\n"
          "# TYPE lunaserver_tx_frames_by_frame counter\n";
    os << "# HELP lunaserver_egress_wire_bytes_estimate Payload bytes plus kOnWireHeaderBytes (66) from AoiMoveCoalesceLedger.h. 66 is ethernet 14 plus IPv4 20 plus TCP 20 plus 12 bytes of options. One accepted frame adds one header. Unit: bytes.\n"
          "# TYPE lunaserver_egress_wire_bytes_estimate counter\n";
    for (int f = 0; f < static_cast<int>(AoiWriteFrame::Count); ++f) {
        const char *name = AoiWriteFrameName(static_cast<AoiWriteFrame>(f));
        os << "lunaserver_tx_frames_by_frame{frame=\"" << name << "\"} "
           << g_tx_frames[f].load(std::memory_order_relaxed) << "\n";
        os << "lunaserver_egress_wire_bytes_estimate{frame=\"" << name << "\"} "
           << g_wire[f].load(std::memory_order_relaxed) << "\n";
    }
    std::vector<int64_t> move_events;
    std::vector<int64_t> move_payload;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        move_events = g_move_frame_events;
        move_payload = g_move_frame_payload;
    }
    EmitQuantiles(
        os, "lunaserver_move_frame_events",
        "Events in one MOVE frame accepted by the connection. One sample is one frame. Capped at 4096. Unit: events.",
        move_events);
    EmitQuantiles(
        os, "lunaserver_move_frame_payload_bytes",
        "Payload bytes of one MOVE frame accepted by the connection, including the 4 byte length prefix. One sample is one frame. Capped at 4096. Unit: bytes.",
        move_payload);
    os << "# HELP lunaserver_egress_control_bytes_total Control-frame on-wire bytes charged against the per-connection egress window (payload plus 66). Unit: bytes.\n"
          "# TYPE lunaserver_egress_control_bytes_total counter\n";
    for (int f = 0; f < static_cast<int>(AoiWriteFrame::Count); ++f) {
        if (static_cast<AoiWriteFrame>(f) == AoiWriteFrame::Move)
            continue;
        const uint64_t n = g_egress_control[f].load(std::memory_order_relaxed);
        os << "lunaserver_egress_control_bytes_total{frame=\""
           << AoiWriteFrameName(static_cast<AoiWriteFrame>(f)) << "\"} " << n << "\n";
    }
}

void WritePrometheusMoveAndLeave(std::ostream &os) {
    os << "# HELP lunaserver_egress_budget_exhausted_total Times Pick returned empty because the per-connection move budget was exhausted. Unit: events.\n"
          "# TYPE lunaserver_egress_budget_exhausted_total counter\n"
       << "lunaserver_egress_budget_exhausted_total "
       << ServerStats::egress_budget_exhausted.load(std::memory_order_relaxed) << "\n";
    os << "# HELP lunaserver_egress_move_wire_bytes_total On-wire bytes for AOI MOVE confirmed into the kernel (payload plus 66). Unit: bytes.\n"
          "# TYPE lunaserver_egress_move_wire_bytes_total counter\n"
       << "lunaserver_egress_move_wire_bytes_total "
       << ServerStats::egress_move_wire_bytes.load(std::memory_order_relaxed) << "\n";
    std::vector<int64_t> silence;
    std::vector<int64_t> visible;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        silence = g_move_silence_ms;
        visible = g_visible_per_viewer;
    }
    EmitQuantiles(
        os, "lunaserver_egress_move_silence_ms",
        "Silence between two kernel-confirmed position writes for the same entity on one connection. Unit: milliseconds.",
        silence);
    EmitQuantiles(os, "lunaserver_aoi_visible_per_viewer",
                  "Visible entity count per viewer sample. Unit: entities.", visible);
    os << "# HELP lunaserver_move_requests_total MOVE requests by result. Unit: requests.\n"
          "# TYPE lunaserver_move_requests_total counter\n"
       << "lunaserver_move_requests_total{result=\"ok\"} " << g_move_req_ok.load() << "\n"
       << "lunaserver_move_requests_total{result=\"stale_seq\"} " << g_move_req_stale.load() << "\n"
       << "lunaserver_move_requests_total{result=\"too_fast\"} " << g_move_req_too_fast.load()
       << "\n"
       << "lunaserver_move_requests_total{result=\"out_of_bounds\"} " << g_move_req_oob.load()
       << "\n"
       << "lunaserver_move_requests_total{result=\"not_on_map\"} " << g_move_req_not_on_map.load()
       << "\n"
       << "lunaserver_move_requests_total{result=\"duplicate_target\"} "
       << g_move_req_dup_target.load() << "\n"
       << "lunaserver_move_requests_total{result=\"disconnected\"} "
       << g_move_req_disconnected.load() << "\n"
       << "lunaserver_move_requests_total{result=\"other\"} " << g_move_req_other.load() << "\n";
    os << "# HELP lunaserver_heartbeat_requests_total Heartbeat requests handled. Unit: requests.\n"
          "# TYPE lunaserver_heartbeat_requests_total counter\n"
       << "lunaserver_heartbeat_requests_total " << g_heartbeat_req.load() << "\n";
    std::vector<int64_t> req_per;
    {
        std::lock_guard<std::mutex> lk(g_move_req_mu);
        req_per = g_move_req_per_conn;
    }
    EmitQuantiles(
        os, "lunaserver_move_requests_per_conn",
        "MOVE requests per connection (or player key) in one-second windows. Unit: requests per second.",
        req_per);
    os << "# HELP lunaserver_aoi_leave_write_fail_total LEAVE pushes the gateway did not accept. Unit: events.\n"
          "# TYPE lunaserver_aoi_leave_write_fail_total counter\n"
       << "lunaserver_aoi_leave_write_fail_total " << g_leave_fail.load(std::memory_order_relaxed)
       << "\n";
    os << "# HELP lunaserver_aoi_leave_write_recovered_total Failed LEAVE that a later send accepted. Unit: events.\n"
          "# TYPE lunaserver_aoi_leave_write_recovered_total counter\n"
       << "lunaserver_aoi_leave_write_recovered_total "
       << g_leave_recovered.load(std::memory_order_relaxed) << "\n";
    os << "# HELP lunaserver_aoi_leave_write_given_up_total Failed LEAVE abandoned before a later send was accepted. Unit: events.\n"
          "# TYPE lunaserver_aoi_leave_write_given_up_total counter\n"
       << "lunaserver_aoi_leave_write_given_up_total "
       << g_leave_give_up.load(std::memory_order_relaxed) << "\n";
    os << "# HELP lunaserver_aoi_leave_write_dropped_total Failed LEAVE dropped because the viewer was offline. Unit: events.\n"
          "# TYPE lunaserver_aoi_leave_write_dropped_total counter\n"
       << "lunaserver_aoi_leave_write_dropped_total{reason=\"viewer_offline\"} "
       << g_leave_dropped_offline.load(std::memory_order_relaxed) << "\n";
    os << "# HELP lunaserver_aoi_leave_pending_drop_total LEAVE pending pairs removed from the retry queue and the evidence table. Unit: pairs.\n"
          "# TYPE lunaserver_aoi_leave_pending_drop_total counter\n";
    const char *drop_names[] = {"viewer_offline", "back_in_window", "version_superseded", "acked",
                                "given_up"};
    for (int i = 0; i < static_cast<int>(AoiLeaveDropReason::Count); ++i) {
        os << "lunaserver_aoi_leave_pending_drop_total{reason=\"" << drop_names[i] << "\"} "
           << g_leave_drop[i].load(std::memory_order_relaxed) << "\n";
    }
    os << "# HELP lunaserver_aoi_leave_pending_inconsistent Evidence rows whose pair is absent from the leave retry queue. Unit: pairs.\n"
          "# TYPE lunaserver_aoi_leave_pending_inconsistent gauge\n"
       << "lunaserver_aoi_leave_pending_inconsistent "
       << g_leave_inconsistent.load(std::memory_order_relaxed) << "\n";
    os << "# HELP lunaserver_aoi_tombstone_move_reject_total MOVE dropped by the post-LEAVE tombstone. Unit: events.\n"
          "# TYPE lunaserver_aoi_tombstone_move_reject_total counter\n"
       << "lunaserver_aoi_tombstone_move_reject_total "
       << g_tomb_reject.load(std::memory_order_relaxed) << "\n";
    os << "# HELP lunaserver_aoi_tombstone_reject_then_enter_total Tombstone-rejected entities that later got ENTER. Unit: entities.\n"
          "# TYPE lunaserver_aoi_tombstone_reject_then_enter_total counter\n"
       << "lunaserver_aoi_tombstone_reject_then_enter_total "
       << g_tomb_then_enter.load(std::memory_order_relaxed) << "\n";

    os << "# HELP lunaserver_aoi_leave_cells LEAVE events by reason and chebyshev cell distance. cells=8 means 8 or more. Unit: events.\n"
          "# TYPE lunaserver_aoi_leave_cells counter\n";
    static const char *kReason[] = {"out_of_window",   "cap_evict",    "disconnect",
                                    "remove_interest", "retry_resend", "reconnect_resync",
                                    "other",           "other"};
    for (int r = 0; r < 8; ++r) {
        for (int c = 0; c < kCellCap; ++c) {
            const uint64_t n = g_leave_cells[r][c].load(std::memory_order_relaxed);
            if (n == 0)
                continue;
            os << "lunaserver_aoi_leave_cells{reason=\"" << kReason[r] << "\",cells=\"" << c
               << "\"} " << n << "\n";
        }
    }

    os << "# HELP lunaserver_move_stage_us Move path stage samples. parked=1 means that connection's unsent queue was above 16KB. parked is omitted when the socket is not in this process. Unit: microseconds.\n"
          "# TYPE lunaserver_move_stage_us histogram\n";
    static const char *kUs[] = {"50",     "100",    "200",    "500",     "1000",
                                "2000",   "5000",   "10000",  "20000",   "50000",
                                "100000", "200000", "500000", "1000000", "+Inf"};
    for (int s = 0; s < static_cast<int>(AoiMoveStage::Count); ++s) {
        const bool socket_known = s == static_cast<int>(AoiMoveStage::ReplyQueue) ||
                                  s == static_cast<int>(AoiMoveStage::ReplySend);
        for (int parked = 0; parked < (socket_known ? 2 : 1); ++parked) {
            if (g_stage_n[s][parked].load(std::memory_order_relaxed) == 0)
                continue;
            const char *parked_label = socket_known ? (parked ? "1" : "0") : "na";
            uint64_t acc = 0;
            for (int b = 0; b < 15; ++b) {
                acc += g_stage[s][parked][b].load(std::memory_order_relaxed);
                os << "lunaserver_move_stage_us_bucket{stage=\""
                   << AoiMoveStageName(static_cast<AoiMoveStage>(s)) << "\",parked=\""
                   << parked_label << "\",le=\"" << kUs[b] << "\"} " << acc << "\n";
            }
            os << "lunaserver_move_stage_us_count{stage=\""
               << AoiMoveStageName(static_cast<AoiMoveStage>(s)) << "\",parked=\"" << parked_label
               << "\"} " << g_stage_n[s][parked].load(std::memory_order_relaxed) << "\n";
        }
    }
    if (g_present_n.load(std::memory_order_relaxed) > 0) {
        os << "# HELP lunaserver_aoi_present_slice_entities_max Largest entity count in one AdvancePresented slice. Unit: entities.\n"
              "# TYPE lunaserver_aoi_present_slice_entities_max gauge\n"
           << "lunaserver_aoi_present_slice_entities_max "
           << g_present_entities_max.load(std::memory_order_relaxed) << "\n";
    }
}

void WritePrometheusConnSamples(std::ostream &os) {
    std::vector<int64_t> fails;
    std::vector<std::pair<uint64_t, uint64_t>> top;
    std::vector<int64_t> tx;
    std::vector<int64_t> recover;
    std::vector<int64_t> unacked, retrans, rto, cwnd, rtt, notsent;
    std::vector<int64_t> backoff, last_ack, last_sent, acked_delta, retrans_delta,
        total_retrans_delta;
    std::vector<std::pair<uint64_t, int64_t>> pending_pairs;
    std::vector<int64_t> stall_age;
    int64_t now_ms = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        fails.reserve(g_conn.size());
        top.reserve(g_conn.size());
        tx.reserve(g_conn.size());
        for (const auto &kv : g_conn) {
            if (kv.second.fail > 0) {
                fails.push_back(static_cast<int64_t>(kv.second.fail));
                top.push_back(std::make_pair(kv.first, kv.second.fail));
            }
            uint64_t sum = 0;
            for (uint64_t b : kv.second.bytes)
                sum += b;
            if (sum > 0)
                tx.push_back(static_cast<int64_t>(sum));
        }
        recover = g_leave_recover_ms;
        pending_pairs.reserve(g_leave_fail_since.size());
        for (const auto &kv : g_leave_fail_since)
            pending_pairs.push_back(std::make_pair(kv.first.viewer, kv.second));
        unacked = g_busy_unacked;
        retrans = g_busy_retrans_v;
        rto = g_busy_rto;
        cwnd = g_busy_cwnd;
        rtt = g_busy_rtt;
        notsent = g_busy_notsent;
        backoff = g_busy_backoff;
        last_ack = g_busy_last_ack;
        last_sent = g_busy_last_sent;
        acked_delta = g_busy_acked_delta;
        retrans_delta = g_busy_retrans_bytes_delta;
        total_retrans_delta = g_busy_total_retrans_delta;
        now_ms = EvidenceNowMs();
        stall_age.reserve(g_stall.size());
        for (const auto &kv : g_stall) {
            if (kv.second.since_ms > 0 && now_ms >= kv.second.since_ms)
                stall_age.push_back(now_ms - kv.second.since_ms);
        }
    }
    uint64_t pending_online = 0;
    uint64_t pending_offline = 0;
    int64_t oldest = -1;
    int64_t oldest_online = -1;
    int64_t oldest_offline = -1;
    const bool know_online = g_online_fn != nullptr;
    for (const auto &row : pending_pairs) {
        if (oldest < 0 || row.second < oldest)
            oldest = row.second;
        if (!know_online)
            continue;
        bool online = false;
        if (g_online_fn(row.first, &online) && online) {
            ++pending_online;
            if (oldest_online < 0 || row.second < oldest_online)
                oldest_online = row.second;
        } else {
            ++pending_offline;
            if (oldest_offline < 0 || row.second < oldest_offline)
                oldest_offline = row.second;
        }
    }
    os << "# HELP lunaserver_aoi_leave_write_pending Failed LEAVE not yet recovered or given up. Unit: pairs.\n"
          "# TYPE lunaserver_aoi_leave_write_pending gauge\n"
       << "lunaserver_aoi_leave_write_pending " << pending_pairs.size() << "\n";
    if (know_online) {
        os << "# HELP lunaserver_aoi_leave_write_pending_viewer Failed LEAVE split by whether the viewer is still connected. Unit: pairs.\n"
              "# TYPE lunaserver_aoi_leave_write_pending_viewer gauge\n";
        os << "lunaserver_aoi_leave_write_pending_viewer{viewer=\"online\"} " << pending_online
           << "\n";
        os << "lunaserver_aoi_leave_write_pending_viewer{viewer=\"offline\"} " << pending_offline
           << "\n";
    }
    if (oldest >= 0 && now_ms >= oldest) {
        os << "# HELP lunaserver_aoi_leave_write_pending_oldest_ms Age of the oldest failed LEAVE still pending. Unit: milliseconds.\n"
              "# TYPE lunaserver_aoi_leave_write_pending_oldest_ms gauge\n"
           << "lunaserver_aoi_leave_write_pending_oldest_ms " << (now_ms - oldest) << "\n";
    }
    if (know_online && (oldest_online >= 0 || oldest_offline >= 0)) {
        os << "# HELP lunaserver_aoi_leave_write_pending_oldest_ms_viewer Age of the oldest failed LEAVE split by viewer connectivity. Empty side is omitted. Unit: milliseconds.\n"
              "# TYPE lunaserver_aoi_leave_write_pending_oldest_ms gauge\n";
        if (oldest_online >= 0 && now_ms >= oldest_online) {
            os << "lunaserver_aoi_leave_write_pending_oldest_ms{viewer=\"online\"} "
               << (now_ms - oldest_online) << "\n";
        }
        if (oldest_offline >= 0 && now_ms >= oldest_offline) {
            os << "lunaserver_aoi_leave_write_pending_oldest_ms{viewer=\"offline\"} "
               << (now_ms - oldest_offline) << "\n";
        }
    }
    os << "# HELP lunaserver_stalled_conns Connections whose kernel unsent plus app buffer is above 16KB right now. Unit: connections.\n"
          "# TYPE lunaserver_stalled_conns gauge\n"
       << "lunaserver_stalled_conns " << stall_age.size() << "\n";
    os << "# HELP lunaserver_stalled_conn_total Distinct connections that have entered the stalled state. Capped at 8192. Unit: connections.\n"
          "# TYPE lunaserver_stalled_conn_total counter\n"
       << "lunaserver_stalled_conn_total " << g_stalled_total.load(std::memory_order_relaxed)
       << "\n";
    EmitQuantiles(
        os, "lunaserver_stalled_conn_age_ms",
        "Age of each connection currently above 16KB unsent. One sample is one connection at scrape time. Unit: milliseconds.",
        stall_age);
    if (fails.empty()) {
        os << "# HELP lunaserver_write_fail_per_conn_count Connections in the write_fail_per_conn quantiles. A connection is included after its first write failure. Unit: connections.\n"
              "# TYPE lunaserver_write_fail_per_conn_count gauge\n"
           << "lunaserver_write_fail_per_conn_count 0\n";
    } else {
        EmitQuantiles(
            os, "lunaserver_write_fail_per_conn",
            "Write failures accumulated on one connection. One sample is one connection that has failed at least once. Connections with zero failures are omitted. Unit: events.",
            fails);
        std::sort(top.begin(), top.end(),
                  [](const std::pair<uint64_t, uint64_t> &a,
                     const std::pair<uint64_t, uint64_t> &b) { return a.second > b.second; });
        os << "# HELP lunaserver_write_fail_conn_top Connections with the most write failures. Unit: events.\n"
              "# TYPE lunaserver_write_fail_conn_top gauge\n";
        const size_t n = std::min<size_t>(10, top.size());
        for (size_t i = 0; i < n; ++i) {
            os << "lunaserver_write_fail_conn_top{rank=\"" << (i + 1) << "\",conn=\""
               << top[i].first << "\"} " << top[i].second << "\n";
        }
    }
    if (tx.empty()) {
        os << "# HELP lunaserver_conn_tx_bytes_count Connections in the conn_tx_bytes quantiles. Unit: connections.\n"
              "# TYPE lunaserver_conn_tx_bytes_count gauge\n"
           << "lunaserver_conn_tx_bytes_count 0\n";
    } else {
        EmitQuantiles(
            os, "lunaserver_conn_tx_bytes",
            "Bytes accepted on one connection during this process. One sample is one connection. Unit: bytes.",
            tx);
    }
    EmitQuantiles(
        os, "lunaserver_aoi_leave_recover_ms",
        "Milliseconds from the first failed LEAVE write to a later accepted write. Unit: milliseconds.",
        recover);
    if (g_busy_samples.load(std::memory_order_relaxed) > 0) {
        os << "# HELP lunaserver_unsent16_samples_total Samples of a connection whose app buffer plus kernel unsent exceeded 16KB. At most one TCP_INFO read per second per connection. Unit: samples.\n"
              "# TYPE lunaserver_unsent16_samples_total counter\n"
           << "lunaserver_unsent16_samples_total " << g_busy_samples.load(std::memory_order_relaxed)
           << "\n";
        os << "# HELP lunaserver_unsent16_class_total How those samples looked. retrans is TCP retransmission. cwnd_low is snd_cwnd at most 2. quiet_tcp has neither. Unit: samples.\n"
              "# TYPE lunaserver_unsent16_class_total counter\n";
        os << "lunaserver_unsent16_class_total{class=\"retrans\"} "
           << g_busy_retrans.load(std::memory_order_relaxed) << "\n";
        os << "lunaserver_unsent16_class_total{class=\"cwnd_low\"} "
           << g_busy_cwnd_low.load(std::memory_order_relaxed) << "\n";
        os << "lunaserver_unsent16_class_total{class=\"quiet_tcp\"} "
           << g_busy_quiet.load(std::memory_order_relaxed) << "\n";
        os << "# HELP lunaserver_unsent16_with_enter_total Samples taken in a second that also accepted an ENTER frame. Unit: samples.\n"
              "# TYPE lunaserver_unsent16_with_enter_total counter\n"
           << "lunaserver_unsent16_with_enter_total "
           << g_busy_with_enter.load(std::memory_order_relaxed) << "\n";
        os << "# HELP lunaserver_unsent16_with_snapshot_total Samples taken in a second that also accepted a full snapshot. Unit: samples.\n"
              "# TYPE lunaserver_unsent16_with_snapshot_total counter\n"
           << "lunaserver_unsent16_with_snapshot_total "
           << g_busy_with_snapshot.load(std::memory_order_relaxed) << "\n";
        os << "# HELP lunaserver_unsent16_tcp_ok_total Samples that read TCP_INFO. Unit: samples.\n"
              "# TYPE lunaserver_unsent16_tcp_ok_total counter\n"
           << "lunaserver_unsent16_tcp_ok_total " << g_busy_tcp_ok.load(std::memory_order_relaxed)
           << "\n";
        EmitQuantiles(
            os, "lunaserver_unsent16_tcpi_unacked",
            "tcpi_unacked while unsent exceeded 16KB. One sample is one TCP_INFO read. Unit: segments.",
            unacked);
        EmitQuantiles(
            os, "lunaserver_unsent16_tcpi_retrans",
            "tcpi_retrans while unsent exceeded 16KB. One sample is one TCP_INFO read. Unit: segments.",
            retrans);
        EmitQuantiles(
            os, "lunaserver_unsent16_tcpi_rto_us",
            "tcpi_rto while unsent exceeded 16KB. One sample is one TCP_INFO read. Unit: microseconds.",
            rto);
        EmitQuantiles(
            os, "lunaserver_unsent16_tcpi_snd_cwnd",
            "tcpi_snd_cwnd while unsent exceeded 16KB. One sample is one TCP_INFO read. Unit: segments.",
            cwnd);
        EmitQuantiles(
            os, "lunaserver_unsent16_tcpi_rtt_us",
            "tcpi_rtt while unsent exceeded 16KB. One sample is one TCP_INFO read. Unit: microseconds.",
            rtt);
        EmitQuantiles(
            os, "lunaserver_unsent16_notsent_bytes",
            "Bytes not yet handed to the NIC, from SIOCOUTQNSD. This header has no tcpi_notsent_bytes. One sample is one read. Unit: bytes.",
            notsent);
        EmitQuantiles(
            os, "lunaserver_unsent16_tcpi_backoff",
            "tcpi_backoff while unsent exceeded 16KB. Omitted when the kernel did not return the field. Unit: steps.",
            backoff);
        EmitQuantiles(os, "lunaserver_unsent16_tcpi_last_ack_recv_ms",
                      "tcpi_last_ack_recv while unsent exceeded 16KB. Unit: milliseconds.",
                      last_ack);
        EmitQuantiles(os, "lunaserver_unsent16_tcpi_last_data_sent_ms",
                      "tcpi_last_data_sent while unsent exceeded 16KB. Unit: milliseconds.",
                      last_sent);
        EmitQuantiles(
            os, "lunaserver_unsent16_tcpi_bytes_acked_delta",
            "Increase of tcpi_bytes_acked between samples. Omitted when the kernel struct did not include the field. Unit: bytes.",
            acked_delta);
        EmitQuantiles(
            os, "lunaserver_unsent16_tcpi_bytes_retrans_delta",
            "Increase of tcpi_bytes_retrans between samples. Omitted when the header has no such field. Unit: bytes.",
            retrans_delta);
        EmitQuantiles(
            os, "lunaserver_unsent16_tcpi_total_retrans_delta",
            "Increase of tcpi_total_retrans between samples. This is the substitute for tcpi_bytes_retrans on headers that lack that field. Unit: segments.",
            total_retrans_delta);
    }
}

}  // namespace aoi_evidence_detail

using namespace aoi_evidence_detail;

void AoiEvidenceWritePrometheus(std::ostream &os) {
    WritePrometheusAcceptCounters(os);
    WritePrometheusMoveAndLeave(os);
    WritePrometheusConnSamples(os);
}

