#pragma once

/**
 * @file AoiEvidenceDetail.h
 * @brief AoiEvidence 实现文件共用的计数器和采样缓冲。
 * 只给 runtime/aoi 里的实现包含。公开入口仍在 AoiEvidence.h。
 */

#include "AoiEvidence.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <netinet/in.h>

namespace aoi_evidence_detail {

constexpr int kCellCap = 9;
constexpr int kFailHistCap = 64;
constexpr uint32_t kTraceCapDefault = 4096;
constexpr uint32_t kTraceCapMax = 65536;
constexpr int kWireHeaderBytes = 66;
constexpr int kBusyMinIntervalMs = 1000;
constexpr size_t kHotSlots = 4096;

struct PairKey {
    uint64_t viewer = 0;
    uint64_t subject = 0;
    bool operator==(const PairKey &o) const { return viewer == o.viewer && subject == o.subject; }
};

struct PairHash {
    size_t operator()(const PairKey &k) const {
        return static_cast<size_t>(k.viewer * 1315423911u) ^ static_cast<size_t>(k.subject);
    }
};

struct ConnAcc {
    uint64_t fail = 0;
    uint64_t bytes[5] = {};
};

struct Stall {
    int64_t since_ms = 0;
    int64_t last_tcp_ms = 0;
    int app = 0;
    int unsent = 0;
    int notsent = -1;
    bool tcp_ok = false;
    bool has_backoff = false;
    bool has_last_ack = false;
    bool has_last_sent = false;
    bool has_acked = false;
    bool has_retrans_bytes = false;
    bool has_total_retrans = false;
    bool prev_acked = false;
    bool prev_retrans_bytes = false;
    bool prev_total_retrans = false;
    uint32_t unacked = 0;
    uint32_t retrans = 0;
    uint32_t backoff = 0;
    uint32_t rto_us = 0;
    uint32_t rtt_us = 0;
    uint32_t cwnd = 0;
    uint32_t last_ack_recv_ms = 0;
    uint32_t last_data_sent_ms = 0;
    int64_t acked_delta = -1;
    int64_t retrans_bytes_delta = -1;
    int64_t total_retrans_delta = -1;
    uint64_t prev_acked_v = 0;
    uint64_t prev_retrans_bytes_v = 0;
    uint32_t prev_total_retrans_v = 0;
    sockaddr_storage peer{};
    socklen_t peer_len = 0;
};

extern std::atomic<uint64_t> g_fail[static_cast<int>(AoiWriteFrame::Count)]
                                   [static_cast<int>(AoiWriteFailReason::Count)];
extern std::atomic<uint64_t> g_tx[static_cast<int>(AoiWriteFrame::Count)];
extern std::atomic<uint64_t> g_leave_fail;
extern std::atomic<uint64_t> g_leave_recovered;
extern std::atomic<uint64_t> g_leave_give_up;
extern std::atomic<uint64_t> g_leave_dropped_offline;
extern std::atomic<uint64_t> g_leave_drop[static_cast<int>(AoiLeaveDropReason::Count)];
extern std::atomic<uint64_t> g_leave_inconsistent;
extern std::vector<int64_t> g_move_frame_events;
extern std::vector<int64_t> g_move_frame_payload;
extern std::vector<int64_t> g_move_silence_ms;
extern std::vector<int64_t> g_visible_per_viewer;
extern std::atomic<uint64_t> g_egress_control[static_cast<int>(AoiWriteFrame::Count)];
extern std::atomic<uint64_t> g_tomb_reject;
extern std::atomic<uint64_t> g_tomb_then_enter;
extern std::atomic<uint64_t> g_leave_cells[8][kCellCap];
extern std::atomic<uint64_t> g_stage[static_cast<int>(AoiMoveStage::Count)][2][16];
extern std::atomic<uint64_t> g_stage_n[static_cast<int>(AoiMoveStage::Count)][2];
extern std::atomic<uint64_t> g_present_n;
extern std::atomic<int64_t> g_present_us_max;
extern std::atomic<int> g_present_entities_max;
extern std::atomic<uint64_t> g_busy_samples;
extern std::atomic<uint64_t> g_busy_retrans;
extern std::atomic<uint64_t> g_busy_cwnd_low;
extern std::atomic<uint64_t> g_busy_quiet;
extern std::atomic<uint64_t> g_busy_with_enter;
extern std::atomic<uint64_t> g_busy_with_snapshot;
extern std::atomic<uint64_t> g_busy_tcp_ok;
extern std::mutex g_mu;
extern std::atomic<int64_t> g_now_override;
void KeepTail(std::vector<int64_t> *v, size_t cap);
extern std::unordered_map<PairKey, int64_t, PairHash> g_leave_fail_since;
extern std::unordered_map<uint64_t, ConnAcc> g_conn;
extern std::unordered_map<uint64_t, Stall> g_stall;
extern std::atomic<uint64_t> g_stalled_total;
extern std::atomic<uint64_t> g_wire[static_cast<int>(AoiWriteFrame::Count)];
extern std::atomic<uint64_t> g_tx_frames[static_cast<int>(AoiWriteFrame::Count)];
extern std::vector<int64_t> g_busy_backoff;
extern std::vector<int64_t> g_busy_last_ack;
extern std::vector<int64_t> g_busy_last_sent;
extern std::vector<int64_t> g_busy_acked_delta;
extern std::vector<int64_t> g_busy_retrans_bytes_delta;
extern std::vector<int64_t> g_busy_total_retrans_delta;
extern std::vector<int64_t> g_leave_recover_ms;
extern std::vector<int64_t> g_busy_unacked;
extern std::vector<int64_t> g_busy_retrans_v;
extern std::vector<int64_t> g_busy_rto;
extern std::vector<int64_t> g_busy_cwnd;
extern std::vector<int64_t> g_busy_rtt;
extern std::vector<int64_t> g_busy_notsent;
extern AoiViewerOnlineFn g_online_fn;

int64_t At(const std::vector<int64_t> &s, double q);
void EmitQuantiles(std::ostream &os, const char *name, const char *help, std::vector<int64_t> s);

}  // namespace aoi_evidence_detail

int64_t EvidenceNowMs();

// 测试重置与连接采样共用同一份状态，访问时须持有 g_mu。
extern std::unordered_set<uint64_t> g_stalled_seen;
void MarkHotLocked();
