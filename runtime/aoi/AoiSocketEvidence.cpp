/** 连接阻塞采样与诊断输出。采样沿用原有互斥量和热连接标记。 */
#include "AoiEvidence.h"
#include "AoiEvidenceDetail.h"
#include "TimeNow.h"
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
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <linux/tcp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#ifndef SIOCOUTQNSD
#define SIOCOUTQNSD 0x894B
#endif

namespace aoi_evidence_detail {
std::atomic<uint64_t> g_enter_sec{0};
std::atomic<uint64_t> g_snap_sec{0};
std::atomic<int64_t> g_sec_bucket{0};

std::atomic<uint8_t> g_hot[kHotSlots];

AoiTcpSampleFn g_tcp_fn = nullptr;
AoiConnPlayerFn g_player_fn = nullptr;

void BumpSec(int64_t now_ms) {
    const int64_t sec = now_ms / 1000;
    const int64_t prev = g_sec_bucket.load(std::memory_order_relaxed);
    if (prev != sec) {
        g_sec_bucket.store(sec, std::memory_order_relaxed);
        g_enter_sec.store(0, std::memory_order_relaxed);
        g_snap_sec.store(0, std::memory_order_relaxed);
    }
}

}  // namespace aoi_evidence_detail
using namespace aoi_evidence_detail;

void AoiNoteCoincidentEnter(bool enter, bool snapshot) {
    if (!enter && !snapshot)
        return;
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    BumpSec(now_ms);
    if (enter)
        g_enter_sec.fetch_add(1, std::memory_order_relaxed);
    if (snapshot)
        g_snap_sec.fetch_add(1, std::memory_order_relaxed);
}

template <typename T> struct HasTcpNotSent {
    template <typename U>
    static auto probe(int) -> decltype(std::declval<U>().tcpi_notsent_bytes, std::true_type{});
    template <typename> static std::false_type probe(...);
    static constexpr bool value = decltype(probe<T>(0))::value;
};

template <typename T> struct HasTcpBytesRetrans {
    template <typename U>
    static auto probe(int) -> decltype(std::declval<U>().tcpi_bytes_retrans, std::true_type{});
    template <typename> static std::false_type probe(...);
    static constexpr bool value = decltype(probe<T>(0))::value;
};

template <typename Info> void ReadOptionalTcp(const Info &info, socklen_t len, AoiTcpSample *out) {
    if constexpr (HasTcpNotSent<Info>::value) {
        const size_t need = offsetof(Info, tcpi_notsent_bytes) + sizeof(info.tcpi_notsent_bytes);
        if (static_cast<size_t>(len) >= need) {
            out->notsent = static_cast<int>(info.tcpi_notsent_bytes);
            out->has_notsent_ioctl = true;
        }
    }
    if constexpr (HasTcpBytesRetrans<Info>::value) {
        const size_t need = offsetof(Info, tcpi_bytes_retrans) + sizeof(info.tcpi_bytes_retrans);
        if (static_cast<size_t>(len) >= need) {
            out->has_bytes_retrans = true;
            out->bytes_retrans = static_cast<uint64_t>(info.tcpi_bytes_retrans);
        }
    }
}

int64_t EvidenceNowMs() {
    const int64_t forced = g_now_override.load(std::memory_order_relaxed);
    if (forced > 0)
        return forced;
    return SteadyNowMs();
}

bool ReadLiveTcp(int fd, AoiTcpSample *out) {
    *out = AoiTcpSample{};
    out->notsent = -1;
    int notsent = 0;
    if (::ioctl(fd, SIOCOUTQNSD, &notsent) == 0 && notsent >= 0) {
        out->notsent = notsent;
        out->has_notsent_ioctl = true;
    }
    tcp_info info;
    std::memset(&info, 0, sizeof(info));
    socklen_t len = sizeof(info);
    if (::getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &len) != 0)
        return false;
    out->ok = true;
    out->unacked = info.tcpi_unacked;
    out->retrans = info.tcpi_retrans;
    out->retransmitting = info.tcpi_retrans > 0 || info.tcpi_retransmits > 0;
    out->rto_us = info.tcpi_rto;
    out->rtt_us = info.tcpi_rtt;
    out->snd_cwnd = info.tcpi_snd_cwnd;
    if (len >= offsetof(tcp_info, tcpi_backoff) + sizeof(info.tcpi_backoff)) {
        out->has_backoff = true;
        out->backoff = info.tcpi_backoff;
    }
    if (len >= offsetof(tcp_info, tcpi_last_ack_recv) + sizeof(info.tcpi_last_ack_recv)) {
        out->has_last_ack_recv = true;
        out->last_ack_recv_ms = info.tcpi_last_ack_recv;
    }
    if (len >= offsetof(tcp_info, tcpi_last_data_sent) + sizeof(info.tcpi_last_data_sent)) {
        out->has_last_data_sent = true;
        out->last_data_sent_ms = info.tcpi_last_data_sent;
    }
    if (len >= offsetof(tcp_info, tcpi_bytes_acked) + sizeof(info.tcpi_bytes_acked)) {
        out->has_bytes_acked = true;
        out->bytes_acked = info.tcpi_bytes_acked;
    }
    if (len >= offsetof(tcp_info, tcpi_total_retrans) + sizeof(info.tcpi_total_retrans)) {
        out->has_total_retrans = true;
        out->total_retrans = info.tcpi_total_retrans;
    }
    ReadOptionalTcp(info, len, out);
    return true;
}

size_t HotIndex(uint64_t conn_id) { return static_cast<size_t>(conn_id % kHotSlots); }

void MarkHotLocked() {
    uint8_t used[kHotSlots];
    std::memset(used, 0, sizeof(used));
    for (const auto &kv : g_stall)
        used[HotIndex(kv.first)] = 1;
    for (size_t i = 0; i < kHotSlots; ++i)
        g_hot[i].store(used[i], std::memory_order_relaxed);
}

void NoteDelta(bool *have_prev, uint64_t *prev, uint64_t now, int64_t *delta) {
    if (*have_prev)
        *delta = now >= *prev ? static_cast<int64_t>(now - *prev) : 0;
    else
        *delta = -1;
    *prev = now;
    *have_prev = true;
}

void ApplyTcpLocked(Stall *st, const AoiTcpSample &tcp) {
    st->tcp_ok = tcp.ok;
    st->notsent = tcp.has_notsent_ioctl ? tcp.notsent : -1;
    st->has_backoff = tcp.has_backoff;
    st->has_last_ack = tcp.has_last_ack_recv;
    st->has_last_sent = tcp.has_last_data_sent;
    st->has_acked = tcp.has_bytes_acked;
    st->has_retrans_bytes = tcp.has_bytes_retrans;
    st->has_total_retrans = tcp.has_total_retrans;
    if (!tcp.ok)
        return;
    st->unacked = tcp.unacked;
    st->retrans = tcp.retrans;
    st->rto_us = tcp.rto_us;
    st->rtt_us = tcp.rtt_us;
    st->cwnd = tcp.snd_cwnd;
    if (tcp.has_backoff)
        st->backoff = tcp.backoff;
    if (tcp.has_last_ack_recv)
        st->last_ack_recv_ms = tcp.last_ack_recv_ms;
    if (tcp.has_last_data_sent)
        st->last_data_sent_ms = tcp.last_data_sent_ms;
    if (tcp.has_bytes_acked)
        NoteDelta(&st->prev_acked, &st->prev_acked_v, tcp.bytes_acked, &st->acked_delta);
    if (tcp.has_bytes_retrans)
        NoteDelta(&st->prev_retrans_bytes, &st->prev_retrans_bytes_v, tcp.bytes_retrans,
                  &st->retrans_bytes_delta);
    if (tcp.has_total_retrans) {
        uint64_t prev = st->prev_total_retrans_v;
        NoteDelta(&st->prev_total_retrans, &prev, tcp.total_retrans, &st->total_retrans_delta);
        st->prev_total_retrans_v = static_cast<uint32_t>(prev);
    }
}

void PushBusyLocked(const Stall &st) {
    if (st.tcp_ok) {
        g_busy_unacked.push_back(st.unacked);
        g_busy_retrans_v.push_back(st.retrans);
        g_busy_rto.push_back(st.rto_us);
        g_busy_cwnd.push_back(st.cwnd);
        g_busy_rtt.push_back(st.rtt_us);
        if (st.has_backoff)
            g_busy_backoff.push_back(st.backoff);
        if (st.has_last_ack)
            g_busy_last_ack.push_back(st.last_ack_recv_ms);
        if (st.has_last_sent)
            g_busy_last_sent.push_back(st.last_data_sent_ms);
        if (st.acked_delta >= 0)
            g_busy_acked_delta.push_back(st.acked_delta);
        if (st.retrans_bytes_delta >= 0)
            g_busy_retrans_bytes_delta.push_back(st.retrans_bytes_delta);
        if (st.total_retrans_delta >= 0)
            g_busy_total_retrans_delta.push_back(st.total_retrans_delta);
    }
    if (st.notsent >= 0)
        g_busy_notsent.push_back(st.notsent);
    KeepTail(&g_busy_unacked, 2048);
    KeepTail(&g_busy_retrans_v, 2048);
    KeepTail(&g_busy_rto, 2048);
    KeepTail(&g_busy_cwnd, 2048);
    KeepTail(&g_busy_rtt, 2048);
    KeepTail(&g_busy_notsent, 2048);
    KeepTail(&g_busy_backoff, 2048);
    KeepTail(&g_busy_last_ack, 2048);
    KeepTail(&g_busy_last_sent, 2048);
    KeepTail(&g_busy_acked_delta, 2048);
    KeepTail(&g_busy_retrans_bytes_delta, 2048);
    KeepTail(&g_busy_total_retrans_delta, 2048);
}

void AoiSetTcpSampleFnForTest(AoiTcpSampleFn fn) { g_tcp_fn = fn; }
void AoiSetEvidenceNowMsForTest(int64_t ms) { g_now_override.store(ms, std::memory_order_relaxed); }
void AoiSetConnPlayerFn(AoiConnPlayerFn fn) { g_player_fn = fn; }
void AoiSetViewerOnlineFn(AoiViewerOnlineFn fn) { g_online_fn = fn; }

void AoiObserveBusySocket(uint64_t conn_id, int fd, int app_bytes, int unsent_bytes) {
    const int pending = (app_bytes > 0 ? app_bytes : 0) + (unsent_bytes > 0 ? unsent_bytes : 0);
    const bool over = pending > 16 * 1024;
    if (conn_id == 0 || (!over && g_hot[HotIndex(conn_id)].load(std::memory_order_relaxed) == 0))
        return;
    if (!g_mu.try_lock())
        return;
    struct Unlock {
        ~Unlock() { g_mu.unlock(); }
    } unlock;

    if (!over) {
        if (g_stall.erase(conn_id) != 0)
            MarkHotLocked();
        return;
    }
    const int64_t now_ms = EvidenceNowMs();
    Stall &st = g_stall[conn_id];
    if (st.since_ms == 0) {
        st.since_ms = now_ms > 0 ? now_ms : 1;
        if (g_stalled_seen.size() < 8192 && g_stalled_seen.insert(conn_id).second)
            g_stalled_total.fetch_add(1, std::memory_order_relaxed);
        g_hot[HotIndex(conn_id)].store(1, std::memory_order_relaxed);
        if (g_tcp_fn == nullptr && fd >= 0 && st.peer_len == 0) {
            socklen_t sl = sizeof(st.peer);
            if (::getpeername(fd, reinterpret_cast<sockaddr *>(&st.peer), &sl) == 0)
                st.peer_len = sl;
        }
    }
    st.app = app_bytes > 0 ? app_bytes : 0;
    st.unsent = unsent_bytes > 0 ? unsent_bytes : 0;
    if (st.last_tcp_ms != 0 && now_ms >= st.last_tcp_ms &&
        now_ms - st.last_tcp_ms < kBusyMinIntervalMs)
        return;
    st.last_tcp_ms = now_ms;
    const int64_t wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count();
    BumpSec(wall_ms);
    if (g_enter_sec.load(std::memory_order_relaxed) > 0)
        g_busy_with_enter.fetch_add(1, std::memory_order_relaxed);
    if (g_snap_sec.load(std::memory_order_relaxed) > 0)
        g_busy_with_snapshot.fetch_add(1, std::memory_order_relaxed);
    g_busy_samples.fetch_add(1, std::memory_order_relaxed);

    AoiTcpSample tcp;
    const bool got = g_tcp_fn != nullptr ? g_tcp_fn(fd, &tcp) : (fd >= 0 && ReadLiveTcp(fd, &tcp));
    if (!got) {
        st.tcp_ok = false;
        st.notsent = -1;
        return;
    }
    ApplyTcpLocked(&st, tcp);
    if (tcp.ok) {
        g_busy_tcp_ok.fetch_add(1, std::memory_order_relaxed);
        const bool retrans = tcp.retransmitting || tcp.retrans > 0;
        const bool cwnd_low = tcp.snd_cwnd > 0 && tcp.snd_cwnd <= 2;
        if (retrans)
            g_busy_retrans.fetch_add(1, std::memory_order_relaxed);
        else if (cwnd_low)
            g_busy_cwnd_low.fetch_add(1, std::memory_order_relaxed);
        else
            g_busy_quiet.fetch_add(1, std::memory_order_relaxed);
    }
    PushBusyLocked(st);
}

namespace {

std::string PeerText(const sockaddr_storage &addr, socklen_t len) {
    if (len == 0)
        return "null";
    char host[64];
    host[0] = '\0';
    unsigned port = 0;
    if (addr.ss_family == AF_INET && len >= static_cast<socklen_t>(sizeof(sockaddr_in))) {
        const auto *in = reinterpret_cast<const sockaddr_in *>(&addr);
        if (::inet_ntop(AF_INET, &in->sin_addr, host, sizeof(host)) == nullptr)
            return "null";
        port = ntohs(in->sin_port);
    } else if (addr.ss_family == AF_INET6 && len >= static_cast<socklen_t>(sizeof(sockaddr_in6))) {
        const auto *in6 = reinterpret_cast<const sockaddr_in6 *>(&addr);
        if (::inet_ntop(AF_INET6, &in6->sin6_addr, host, sizeof(host)) == nullptr)
            return "null";
        port = ntohs(in6->sin6_port);
    } else {
        return "null";
    }
    char buf[96];
    std::snprintf(buf, sizeof(buf), "\"%s:%u\"", host, port);
    return buf;
}

}  // namespace

std::string AoiStalledJson(int n) {
    if (n <= 0)
        n = 20;
    if (n > 100)
        n = 100;
    struct Row {
        uint64_t conn = 0;
        Stall st;
        uint64_t fail = 0;
        uint64_t bytes[5] = {};
    };
    std::vector<Row> rows;
    int64_t now_ms = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        now_ms = EvidenceNowMs();
        rows.reserve(g_stall.size());
        for (const auto &kv : g_stall) {
            Row row;
            row.conn = kv.first;
            row.st = kv.second;
            auto it = g_conn.find(kv.first);
            if (it != g_conn.end()) {
                row.fail = it->second.fail;
                for (int i = 0; i < 5; ++i)
                    row.bytes[i] = it->second.bytes[i];
            }
            rows.push_back(row);
        }
    }
    std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) {
        if (a.st.unsent != b.st.unsent)
            return a.st.unsent > b.st.unsent;
        return a.conn < b.conn;
    });
    if (static_cast<int>(rows.size()) > n)
        rows.resize(static_cast<size_t>(n));
    std::string out = "{\"conns\":[";
    for (size_t i = 0; i < rows.size(); ++i) {
        const Row &row = rows[i];
        uint64_t player = 0;
        const bool have_player = g_player_fn != nullptr && g_player_fn(row.conn, &player);
        const int64_t age =
            row.st.since_ms > 0 && now_ms >= row.st.since_ms ? now_ms - row.st.since_ms : 0;
        uint64_t sum = 0;
        for (uint64_t b : row.bytes)
            sum += b;
        if (i)
            out.push_back(',');
        auto add_u = [&](const char *key, bool has, uint64_t v) {
            out += "\"";
            out += key;
            out += "\":";
            if (!has)
                out += "null";
            else
                out += std::to_string(v);
        };
        auto add_i = [&](const char *key, int64_t v) {
            out += "\"";
            out += key;
            out += "\":";
            if (v < 0)
                out += "null";
            else
                out += std::to_string(v);
        };
        out += "{\"conn_id\":" + std::to_string(row.conn) + ",\"player_id\":";
        out += have_player ? std::to_string(player) : "null";
        out += ",\"peer\":" + PeerText(row.st.peer, row.st.peer_len);
        out += ",\"unsent_bytes\":" + std::to_string(row.st.unsent);
        out += ",\"app_bytes\":" + std::to_string(row.st.app) + ",";
        add_u("tcpi_unacked", row.st.tcp_ok, row.st.unacked);
        out.push_back(',');
        add_u("tcpi_retrans", row.st.tcp_ok, row.st.retrans);
        out.push_back(',');
        add_u("tcpi_backoff", row.st.has_backoff, row.st.backoff);
        out.push_back(',');
        add_u("tcpi_rto_us", row.st.tcp_ok, row.st.rto_us);
        out.push_back(',');
        add_u("tcpi_rtt_us", row.st.tcp_ok, row.st.rtt_us);
        out.push_back(',');
        add_u("tcpi_snd_cwnd", row.st.tcp_ok, row.st.cwnd);
        out.push_back(',');
        add_u("tcpi_last_ack_recv_ms", row.st.has_last_ack, row.st.last_ack_recv_ms);
        out.push_back(',');
        add_u("tcpi_last_data_sent_ms", row.st.has_last_sent, row.st.last_data_sent_ms);
        out.push_back(',');
        add_i("tcpi_bytes_acked_delta", row.st.has_acked ? row.st.acked_delta : -1);
        out.push_back(',');
        add_i("tcpi_bytes_retrans_delta",
              row.st.has_retrans_bytes ? row.st.retrans_bytes_delta : -1);
        out.push_back(',');
        add_i("tcpi_total_retrans_delta",
              row.st.has_total_retrans ? row.st.total_retrans_delta : -1);
        out.push_back(',');
        add_i("notsent_bytes", row.st.notsent);
        out += ",\"notsent_source\":\"SIOCOUTQNSD\",\"age_ms\":" + std::to_string(age);
        out += ",\"write_fail\":" + std::to_string(row.fail) + ",";
        out += "\"bytes\":{";
        const char *names[] = {"move", "reply", "enter", "leave", "other"};
        for (int b = 0; b < 5; ++b) {
            if (b)
                out.push_back(',');
            char share[32];
            if (sum == 0)
                std::snprintf(share, sizeof(share), "null");
            else
                std::snprintf(share, sizeof(share), "%.4f",
                              static_cast<double>(row.bytes[b]) / static_cast<double>(sum));
            char piece[96];
            std::snprintf(piece, sizeof(piece), "\"%s\":%llu,\"%s_share\":%s", names[b],
                          static_cast<unsigned long long>(row.bytes[b]), names[b], share);
            out += piece;
        }
        out += "}}";
    }
    out += "]}\n";
    return out;
}
