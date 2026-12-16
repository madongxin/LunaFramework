/**
 * @file AoiEvidence.cpp
 * @brief AoiEvidence 实现：计数器、采样缓冲与 JSON 导出。Prometheus 文本在 AoiEvidencePrometheus.cpp。
 */

#include "AoiEvidence.h"
#include "ReplyTraffic.h"
#include "AoiEvidenceDetail.h"
#include "ServerStats.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "AoiTraceConfig.h"

namespace aoi_evidence_detail {




std::atomic<uint64_t> g_fail[static_cast<int>(AoiWriteFrame::Count)]
                            [static_cast<int>(AoiWriteFailReason::Count)];
std::atomic<uint64_t> g_tx[static_cast<int>(AoiWriteFrame::Count)];
std::atomic<uint64_t> g_leave_fail{0};
std::atomic<uint64_t> g_leave_recovered{0};
std::atomic<uint64_t> g_leave_give_up{0};
std::atomic<uint64_t> g_leave_dropped_offline{0};
std::atomic<uint64_t> g_leave_drop[static_cast<int>(AoiLeaveDropReason::Count)];
std::atomic<uint64_t> g_leave_inconsistent{0};
std::vector<int64_t> g_move_frame_events;
std::vector<int64_t> g_move_frame_payload;
std::vector<int64_t> g_move_silence_ms;
std::vector<int64_t> g_visible_per_viewer;
std::atomic<uint64_t> g_egress_control[static_cast<int>(AoiWriteFrame::Count)];
AoiControlBudgetFn g_control_budget_fn = nullptr;
AoiViewerUnsentFn g_unsent_fn = nullptr;
std::atomic<uint64_t> g_tomb_reject{0};
std::atomic<uint64_t> g_tomb_then_enter{0};
std::atomic<uint64_t> g_leave_cells[8][kCellCap];
std::atomic<uint64_t> g_stage[static_cast<int>(AoiMoveStage::Count)][2][16];
std::atomic<uint64_t> g_stage_n[static_cast<int>(AoiMoveStage::Count)][2];
std::atomic<uint64_t> g_present_n{0};
std::atomic<int64_t> g_present_us_max{0};
std::atomic<int> g_present_entities_max{0};

std::atomic<uint64_t> g_busy_samples{0};
std::atomic<uint64_t> g_busy_retrans{0};
std::atomic<uint64_t> g_busy_cwnd_low{0};
std::atomic<uint64_t> g_busy_quiet{0};
std::atomic<uint64_t> g_busy_with_enter{0};
std::atomic<uint64_t> g_busy_with_snapshot{0};
std::atomic<uint64_t> g_busy_tcp_ok{0};

std::mutex g_mu;
std::unordered_map<PairKey, int64_t, PairHash> g_leave_fail_since;

std::unordered_map<uint64_t, ConnAcc> g_conn;
std::unordered_map<uint64_t, Stall> g_stall;

std::atomic<uint64_t> g_stalled_total{0};
std::atomic<uint64_t> g_wire[static_cast<int>(AoiWriteFrame::Count)];
std::atomic<uint64_t> g_tx_frames[static_cast<int>(AoiWriteFrame::Count)];
std::atomic<int64_t> g_now_override{0};

AoiViewerOnlineFn g_online_fn = nullptr;

std::vector<int64_t> g_busy_backoff;
std::vector<int64_t> g_busy_last_ack;
std::vector<int64_t> g_busy_last_sent;
std::vector<int64_t> g_busy_acked_delta;
std::vector<int64_t> g_busy_retrans_bytes_delta;
std::vector<int64_t> g_busy_total_retrans_delta;
std::unordered_map<uint64_t, uint8_t> g_tomb_waiting_enter;
std::vector<int64_t> g_leave_recover_ms;
std::vector<int64_t> g_busy_unacked;
std::vector<int64_t> g_busy_retrans_v;
std::vector<int64_t> g_busy_rto;
std::vector<int64_t> g_busy_cwnd;
std::vector<int64_t> g_busy_rtt;
std::vector<int64_t> g_busy_notsent;

thread_local int g_move_timing = 0;

struct TraceSlot {
    AoiTraceFields ev;
};
std::mutex g_trace_mu;
std::vector<TraceSlot> g_trace;
uint32_t g_trace_i = 0;
uint32_t g_trace_n = 0;
int g_trace_on = -1;
int g_trace_sample = 1;
int g_trace_max_viewers = 0;
std::unordered_set<uint64_t> g_trace_viewers;
std::atomic<uint32_t> g_trace_seq{0};

int TraceOn() {
    if (g_trace_on >= 0)
        return g_trace_on;
    g_trace_on = AoiTraceEnabledFromEnv() ? 1 : 0;
    uint32_t cap = kTraceCapDefault;
    AoiTraceCapFromEnv(16, kTraceCapMax, &cap);
    AoiTraceSampleFromEnv(&g_trace_sample);
    AoiTraceMaxViewersFromEnv(&g_trace_max_viewers);
    if (g_trace_on)
        g_trace.resize(cap);
    return g_trace_on;
}

int StageBucket(int64_t us) {
    static const int64_t kEdge[] = {50,    100,   200,   500,    1000,   2000,   5000,
                                    10000, 20000, 50000, 100000, 200000, 500000, 1000000};
    for (int i = 0; i < 14; ++i) {
        if (us <= kEdge[i])
            return i;
    }
    return 14;
}

void KeepTail(std::vector<int64_t> *v, size_t cap) {
    if (v->size() <= cap)
        return;
    v->erase(v->begin(), v->begin() + static_cast<std::ptrdiff_t>(v->size() - cap));
}

int64_t At(const std::vector<int64_t> &s, double q) {
    if (s.empty())
        return 0;
    size_t idx = static_cast<size_t>(q * static_cast<double>(s.size() - 1));
    if (idx >= s.size())
        idx = s.size() - 1;
    return s[idx];
}

void EmitQuantiles(std::ostream &os, const char *name, const char *help, std::vector<int64_t> s) {
    if (s.empty())
        return;
    std::sort(s.begin(), s.end());
    os << "# HELP " << name << " " << help << "\n# TYPE " << name << " gauge\n";
    os << name << "{quantile=\"0.5\"} " << At(s, 0.50) << "\n";
    os << name << "{quantile=\"0.9\"} " << At(s, 0.90) << "\n";
    os << name << "{quantile=\"0.95\"} " << At(s, 0.95) << "\n";
    os << name << "{quantile=\"0.99\"} " << At(s, 0.99) << "\n";
    os << name << "{quantile=\"1\"} " << s.back() << "\n";
    os << "# HELP " << name << "_count Samples behind the quantiles. Unit: samples.\n";
    os << "# TYPE " << name << "_count gauge\n";
    os << name << "_count " << s.size() << "\n";
}

}  // namespace
using namespace aoi_evidence_detail;

const char *AoiWriteFrameName(AoiWriteFrame frame) {
    switch (frame) {
    case AoiWriteFrame::Enter:
        return "enter";
    case AoiWriteFrame::Leave:
        return "leave";
    case AoiWriteFrame::Move:
        return "move";
    case AoiWriteFrame::Reply:
        return "reply";
    case AoiWriteFrame::MoveReply:
        return "move_reply";
    case AoiWriteFrame::Heartbeat:
        return "heartbeat";
    case AoiWriteFrame::Snapshot:
        return "snapshot";
    case AoiWriteFrame::Reliable:
        return "reliable";
    case AoiWriteFrame::Other:
        return "other";
    case AoiWriteFrame::Count:
        break;
    }
    return "other";
}

const char *AoiWriteFailReasonName(AoiWriteFailReason reason) {
    switch (reason) {
    case AoiWriteFailReason::Blocked:
        return "blocked";
    case AoiWriteFailReason::QueueFull:
        return "queue_full";
    case AoiWriteFailReason::TimedWait:
        return "timed_wait";
    case AoiWriteFailReason::Closed:
        return "closed";
    case AoiWriteFailReason::NoSession:
        return "no_session";
    case AoiWriteFailReason::Suppress:
        return "suppress";
    case AoiWriteFailReason::Count:
        break;
    }
    return "other";
}

const char *AoiMoveStageName(AoiMoveStage stage) {
    switch (stage) {
    case AoiMoveStage::SerialQueue:
        return "serial_queue";
    case AoiMoveStage::LockWait:
        return "lock_wait";
    case AoiMoveStage::LockHold:
        return "lock_hold";
    case AoiMoveStage::MoveExec:
        return "move_exec";
    case AoiMoveStage::ReplyQueue:
        return "reply_queue";
    case AoiMoveStage::ReplySend:
        return "reply_send";
    case AoiMoveStage::PresentSlice:
        return "present_slice";
    case AoiMoveStage::IngressFence:
        return "ingress_fence";
    case AoiMoveStage::WorkerFence:
        return "worker_fence";
    case AoiMoveStage::MapQueue:
        return "map_queue";
    case AoiMoveStage::MapHandle:
        return "map_handle";
    case AoiMoveStage::MapRoundTrip:
        return "map_round_trip";
    case AoiMoveStage::WorkerBusy:
        return "worker_busy";
    case AoiMoveStage::Count:
        break;
    }
    return "other";
}

bool AoiTraceEnabled() { return TraceOn() != 0; }

void AoiNoteWriteFail(uint64_t conn_id, AoiWriteFrame frame, AoiWriteFailReason reason) {
    const int f = static_cast<int>(frame);
    const int r = static_cast<int>(reason);
    if (f < 0 || f >= static_cast<int>(AoiWriteFrame::Count) || r < 0 ||
        r >= static_cast<int>(AoiWriteFailReason::Count))
        return;
    g_fail[f][r].fetch_add(1, std::memory_order_relaxed);
    if (conn_id == 0)
        return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_conn.size() < 8192 || g_conn.count(conn_id) != 0)
        g_conn[conn_id].fail += 1;
}

int FrameBucket(AoiWriteFrame frame) {
    switch (frame) {
    case AoiWriteFrame::Move:
        return 0;
    case AoiWriteFrame::Reply:
    case AoiWriteFrame::MoveReply:
        return 1;
    case AoiWriteFrame::Enter:
        return 2;
    case AoiWriteFrame::Leave:
        return 3;
    default:
        return 4;
    }
}

void AoiNoteMoveFrameSample(int events, int payload_bytes) {
    if (events <= 0 || payload_bytes < 0)
        return;
    std::lock_guard<std::mutex> lk(g_mu);
    g_move_frame_events.push_back(events);
    g_move_frame_payload.push_back(payload_bytes);
    KeepTail(&g_move_frame_events, 4096);
    KeepTail(&g_move_frame_payload, 4096);
}

void AoiSetControlBudgetFn(AoiControlBudgetFn fn) { g_control_budget_fn = fn; }

void AoiNoteEgressControlWire(AoiWriteFrame frame, uint64_t wire_bytes) {
    const int f = static_cast<int>(frame);
    if (f < 0 || f >= static_cast<int>(AoiWriteFrame::Count) || wire_bytes == 0)
        return;
    if (frame == AoiWriteFrame::Move)
        return;
    g_egress_control[f].fetch_add(wire_bytes, std::memory_order_relaxed);
}

void AoiNoteMoveSilenceMs(int64_t silence_ms) {
    if (silence_ms < 0)
        return;
    std::lock_guard<std::mutex> lk(g_mu);
    g_move_silence_ms.push_back(silence_ms);
    KeepTail(&g_move_silence_ms, 4096);
}

void AoiNoteVisiblePerViewer(int n) {
    if (n < 0)
        return;
    std::lock_guard<std::mutex> lk(g_mu);
    g_visible_per_viewer.push_back(n);
    KeepTail(&g_visible_per_viewer, 4096);
}

std::atomic<uint64_t> g_move_req_ok{0};
std::atomic<uint64_t> g_move_req_stale{0};
std::atomic<uint64_t> g_move_req_too_fast{0};
std::atomic<uint64_t> g_move_req_oob{0};
std::atomic<uint64_t> g_move_req_not_on_map{0};
std::atomic<uint64_t> g_move_req_dup_target{0};
std::atomic<uint64_t> g_move_req_disconnected{0};
std::atomic<uint64_t> g_move_req_other{0};
std::atomic<uint64_t> g_heartbeat_req{0};
std::vector<int64_t> g_move_req_per_conn;
std::mutex g_move_req_mu;
std::unordered_map<uint64_t, uint64_t> g_move_req_window;
int64_t g_move_req_window_ms = 0;

void AoiNoteMoveRequest(const char *result, uint64_t conn_or_player_key) {
    if (!result)
        result = "other";
    if (std::strcmp(result, "ok") == 0)
        g_move_req_ok.fetch_add(1, std::memory_order_relaxed);
    else if (std::strcmp(result, "stale_seq") == 0)
        g_move_req_stale.fetch_add(1, std::memory_order_relaxed);
    else if (std::strcmp(result, "too_fast") == 0)
        g_move_req_too_fast.fetch_add(1, std::memory_order_relaxed);
    else if (std::strcmp(result, "out_of_bounds") == 0)
        g_move_req_oob.fetch_add(1, std::memory_order_relaxed);
    else if (std::strcmp(result, "not_on_map") == 0)
        g_move_req_not_on_map.fetch_add(1, std::memory_order_relaxed);
    else if (std::strcmp(result, "duplicate_target") == 0)
        g_move_req_dup_target.fetch_add(1, std::memory_order_relaxed);
    else if (std::strcmp(result, "disconnected") == 0)
        g_move_req_disconnected.fetch_add(1, std::memory_order_relaxed);
    else
        g_move_req_other.fetch_add(1, std::memory_order_relaxed);
    if (conn_or_player_key == 0)
        return;
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    std::lock_guard<std::mutex> lk(g_move_req_mu);
    if (g_move_req_window_ms == 0 || now - g_move_req_window_ms >= 1000) {
        for (const auto &kv : g_move_req_window)
            g_move_req_per_conn.push_back(static_cast<int64_t>(kv.second));
        KeepTail(&g_move_req_per_conn, 4096);
        g_move_req_window.clear();
        g_move_req_window_ms = now;
    }
    g_move_req_window[conn_or_player_key] += 1;
}

void AoiNoteHeartbeatRequest() { g_heartbeat_req.fetch_add(1, std::memory_order_relaxed); }

void AoiNoteDuplicateMoveTarget() { g_move_req_dup_target.fetch_add(1, std::memory_order_relaxed); }

void AoiNoteTxBytes(AoiWriteFrame frame, uint64_t bytes, uint64_t conn_id) {
    const int f = static_cast<int>(frame);
    if (f < 0 || f >= static_cast<int>(AoiWriteFrame::Count) || bytes == 0)
        return;
    g_tx[f].fetch_add(bytes, std::memory_order_relaxed);
    g_tx_frames[f].fetch_add(1, std::memory_order_relaxed);
    g_wire[f].fetch_add(bytes + static_cast<uint64_t>(kWireHeaderBytes), std::memory_order_relaxed);
    if (frame != AoiWriteFrame::Move) {
        AoiNoteEgressControlWire(frame, bytes + static_cast<uint64_t>(kWireHeaderBytes));
        if (g_control_budget_fn && conn_id != 0)
            g_control_budget_fn(conn_id, frame, static_cast<int>(bytes));
    }
    if (conn_id == 0)
        return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_conn.size() < 8192 || g_conn.count(conn_id) != 0) {
        const int bucket = FrameBucket(frame);
        g_conn[conn_id].bytes[bucket] += bytes;
    }
}

void AoiSetViewerUnsentFnForTest(AoiViewerUnsentFn fn) { g_unsent_fn = fn; }

int AoiViewerUnsentBytes(uint64_t viewer_id) {
    if (viewer_id == 0 || g_unsent_fn == nullptr)
        return -1;
    return g_unsent_fn(viewer_id);
}

void AoiNoteTombstoneReject(uint64_t entity_id) {
    g_tomb_reject.fetch_add(1, std::memory_order_relaxed);
    if (entity_id == 0)
        return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_tomb_waiting_enter.size() < 8192)
        g_tomb_waiting_enter[entity_id] = 1;
}

void AoiNoteTombstoneEnter(uint64_t entity_id) {
    if (entity_id == 0)
        return;
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_tomb_waiting_enter.find(entity_id);
    if (it == g_tomb_waiting_enter.end())
        return;
    g_tomb_waiting_enter.erase(it);
    g_tomb_then_enter.fetch_add(1, std::memory_order_relaxed);
}

void AoiNoteLeaveCells(int reason, int chebyshev_cells) {
    if (reason < 0 || reason >= 8 || chebyshev_cells < 0)
        return;
    const int cell = chebyshev_cells >= kCellCap ? kCellCap - 1 : chebyshev_cells;
    g_leave_cells[reason][cell].fetch_add(1, std::memory_order_relaxed);
}

void AoiNoteMoveStage(AoiMoveStage stage, int64_t us, bool unsent_over_16kb, bool unsent_known) {
    const int s = static_cast<int>(stage);
    if (s < 0 || s >= static_cast<int>(AoiMoveStage::Count) || us < 0)
        return;
    const int parked = unsent_known ? (unsent_over_16kb ? 1 : 0) : 0;
    if (!unsent_known && stage != AoiMoveStage::PresentSlice) {
        g_stage[s][0][StageBucket(us)].fetch_add(1, std::memory_order_relaxed);
        g_stage_n[s][0].fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_stage[s][parked][StageBucket(us)].fetch_add(1, std::memory_order_relaxed);
    g_stage_n[s][parked].fetch_add(1, std::memory_order_relaxed);
}

void AoiNotePresentSlice(int64_t us, int entities) {
    if (us < 0)
        return;
    AoiNoteMoveStage(AoiMoveStage::PresentSlice, us, false, true);
    g_present_n.fetch_add(1, std::memory_order_relaxed);
    int64_t prev = g_present_us_max.load(std::memory_order_relaxed);
    while (us > prev &&
           !g_present_us_max.compare_exchange_weak(prev, us, std::memory_order_relaxed)) {
    }
    int ent_prev = g_present_entities_max.load(std::memory_order_relaxed);
    while (entities > ent_prev && !g_present_entities_max.compare_exchange_weak(
                                      ent_prev, entities, std::memory_order_relaxed)) {
    }
}

void AoiEnterMoveTiming() { ++g_move_timing; }
void AoiLeaveMoveTiming() {
    if (g_move_timing > 0)
        --g_move_timing;
}
bool AoiInMoveTiming() { return g_move_timing > 0; }

void AoiTrace(const AoiTraceFields &ev) {
    if (!TraceOn() || g_trace.empty())
        return;
    const uint32_t n = g_trace_seq.fetch_add(1, std::memory_order_relaxed);
    if (g_trace_sample > 1 && (n % static_cast<uint32_t>(g_trace_sample)) != 0)
        return;
    std::lock_guard<std::mutex> lk(g_trace_mu);
    if (g_trace_max_viewers > 0 && ev.viewer != 0) {
        if (g_trace_viewers.count(ev.viewer) == 0) {
            if (static_cast<int>(g_trace_viewers.size()) >= g_trace_max_viewers)
                return;
            g_trace_viewers.insert(ev.viewer);
        }
    }
    if (g_trace.empty())
        return;
    g_trace[g_trace_i].ev = ev;
    g_trace_i = (g_trace_i + 1) % static_cast<uint32_t>(g_trace.size());
    if (g_trace_n < g_trace.size())
        ++g_trace_n;
}

std::unordered_set<uint64_t> g_stalled_seen;

std::string AoiTraceJson(uint64_t viewer, uint64_t subject, int limit) {
    if (!TraceOn())
        return "{\"enabled\":false,\"events\":[]}\n";
    if (limit <= 0)
        limit = 50;
    if (limit > 500)
        limit = 500;
    std::vector<AoiTraceFields> rows;
    {
        std::lock_guard<std::mutex> lk(g_trace_mu);
        if (g_trace.empty() || g_trace_n == 0)
            return "{\"enabled\":true,\"events\":[]}\n";
        const uint32_t cap = static_cast<uint32_t>(g_trace.size());
        for (uint32_t n = 0; n < g_trace_n; ++n) {
            const uint32_t idx = (g_trace_i + cap - 1 - n) % cap;
            const AoiTraceFields &ev = g_trace[idx].ev;
            if (viewer != 0 && ev.viewer != viewer)
                continue;
            if (subject != 0 && ev.subject != subject)
                continue;
            rows.push_back(ev);
            if (static_cast<int>(rows.size()) >= limit)
                break;
        }
    }
    std::string out = "{\"enabled\":true,\"events\":[";
    for (size_t i = 0; i < rows.size(); ++i) {
        const AoiTraceFields &ev = rows[i];
        if (i)
            out.push_back(',');
        const std::string offer = ev.offer_ms > 0 ? std::to_string(ev.offer_ms) : "null";
        const std::string buffer = ev.buffer_ms > 0 ? std::to_string(ev.buffer_ms) : "null";
        const std::string kernel = ev.kernel_ms > 0 ? std::to_string(ev.kernel_ms) : "null";
        char buf[384];
        std::snprintf(buf, sizeof(buf),
                      "{\"viewer\":%llu,\"subject\":%llu,\"op\":%d,\"version\":%llu,"
                      "\"offer_ms\":%s,\"buffer_ms\":%s,\"kernel_ms\":%s,\"fail\":%d}",
                      static_cast<unsigned long long>(ev.viewer),
                      static_cast<unsigned long long>(ev.subject), ev.op,
                      static_cast<unsigned long long>(ev.version), offer.c_str(), buffer.c_str(),
                      kernel.c_str(), ev.fail);
        out += buf;
    }
    out += "]}\n";
    return out;
}

void AoiResetEvidenceForTest() {
    reply_traffic::Reset();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_conn.clear();
        g_stall.clear();
        g_stalled_seen.clear();
        g_leave_fail_since.clear();
        g_move_frame_events.clear();
        g_move_frame_payload.clear();
        g_move_silence_ms.clear();
        g_visible_per_viewer.clear();
        g_leave_recover_ms.clear();
        g_busy_unacked.clear();
        g_busy_retrans_v.clear();
        g_busy_rto.clear();
        g_busy_cwnd.clear();
        g_busy_rtt.clear();
        g_busy_notsent.clear();
        g_busy_backoff.clear();
        g_busy_last_ack.clear();
        g_busy_last_sent.clear();
        g_busy_acked_delta.clear();
        g_busy_retrans_bytes_delta.clear();
        g_busy_total_retrans_delta.clear();
        MarkHotLocked();
    }
    for (int f = 0; f < static_cast<int>(AoiWriteFrame::Count); ++f) {
        g_tx[f].store(0, std::memory_order_relaxed);
        g_tx_frames[f].store(0, std::memory_order_relaxed);
        g_wire[f].store(0, std::memory_order_relaxed);
        g_egress_control[f].store(0, std::memory_order_relaxed);
        for (int r = 0; r < static_cast<int>(AoiWriteFailReason::Count); ++r)
            g_fail[f][r].store(0, std::memory_order_relaxed);
    }
    ServerStats::egress_budget_exhausted.store(0, std::memory_order_relaxed);
    ServerStats::egress_hard_silence_warn.store(0, std::memory_order_relaxed);
    ServerStats::egress_move_wire_bytes.store(0, std::memory_order_relaxed);
    ServerStats::egress_admitted_bytes.store(0, std::memory_order_relaxed);
    g_leave_fail.store(0, std::memory_order_relaxed);
    g_leave_recovered.store(0, std::memory_order_relaxed);
    g_leave_give_up.store(0, std::memory_order_relaxed);
    g_leave_dropped_offline.store(0, std::memory_order_relaxed);
    for (int i = 0; i < static_cast<int>(AoiLeaveDropReason::Count); ++i)
        g_leave_drop[i].store(0, std::memory_order_relaxed);
    g_leave_inconsistent.store(0, std::memory_order_relaxed);
    g_unsent_fn = nullptr;
    g_busy_samples.store(0, std::memory_order_relaxed);
    g_busy_retrans.store(0, std::memory_order_relaxed);
    g_busy_cwnd_low.store(0, std::memory_order_relaxed);
    g_busy_quiet.store(0, std::memory_order_relaxed);
    g_busy_with_enter.store(0, std::memory_order_relaxed);
    g_busy_with_snapshot.store(0, std::memory_order_relaxed);
    g_busy_tcp_ok.store(0, std::memory_order_relaxed);
    g_stalled_total.store(0, std::memory_order_relaxed);
    g_now_override.store(0, std::memory_order_relaxed);
}
