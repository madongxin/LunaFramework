/**
 * @file TcpConnection.cpp
 * @brief TcpConnection 读写与关闭路径。
 */

#include "TcpConnection.h"
#include "TimeNow.h"
#include "Buffer.h"
#include "Channel.h"
#include "common.h"
#include "EventLoop.h"
#include "MoveSendConfig.h"
#include "PacketTiming.h"
#include "ParkProbe.h"
#include "RecentSamples.h"
#include "ServerStats.h"
#include "SendPressure.h"
#include "TimeStamp.h"
#include "Logging.h"
#include <sys/sendfile.h>
#include <algorithm>
#include <unordered_set>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <unistd.h>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <arpa/inet.h>
#include "NetIoEnvConfig.h"

#ifndef SIOCOUTQNSD
#define SIOCOUTQNSD 0x894B
#endif

namespace {
// 和 ConnectionEstablished 里的 TCP_NOTSENT_LOWAT 是同一个上限。
// 超过之后 write 会返回 EAGAIN。没到这个值就写出，不要把位置拦在应用缓冲里。
constexpr int kLatestMoveKernelBudget = 16 * 1024;
// 普通/战斗表现推送软水位必须严格高于 MOVE 内核停放阈值(16KB)，留出 8KB 专属余量，
// 消除“MOVE 写到 16KB 反而把 8KB 水位的 Cast/Damage/Buff 挤掉”的水位倒挂。
constexpr int kNormalPushWatermarkBytes = 24 * 1024;
constexpr int kUrgentPushWatermarkBytes = 32 * 1024;

int64_t HoldNowMs() { return SteadyNowMs(); }
}  // namespace

int LatestMoveKernelBudgetBytes() { return kLatestMoveKernelBudget; }
int NormalPushWatermarkBytes() { return kNormalPushWatermarkBytes; }
int UrgentPushWatermarkBytes() { return kUrgentPushWatermarkBytes; }

bool ShouldAcceptSoftPush(int pending_bytes, int frame_len, bool urgent) {
    if (pending_bytes <= 0)
        return true;
    const int cap = urgent ? kUrgentPushWatermarkBytes : kNormalPushWatermarkBytes;
    return pending_bytes + frame_len <= cap;
}

ParkedMoveDecision DecideParkedMove(bool /*retransmitting*/, int unsent_bytes, int64_t /*age_ms*/) {
    // 重传计数在正常发送时也会大于 0，不能拿它当「先别写位置」。
    // 停放了多久也不在这里强制写出。只有还没交给网卡的字节超过 16KB，才继续停放。
    if (unsent_bytes > kLatestMoveKernelBudget)
        return ParkedMoveDecision::SkipUnsent;
    return ParkedMoveDecision::WriteRoom;
}

TcpConnection::TcpConnection(EventLoop *loop, int connfd, uint64_t connid)
    : connfd_(connfd)
    , connid_(connid)
    , state_(ConnectionState::Invalid)
    , loop_(loop)
    , max_read_buf_bytes_(static_cast<size_t>(kDefaultMaxReadBufBytes))
    , max_send_buf_bytes_(static_cast<size_t>(kDefaultMaxSendBufBytes))
    , force_closed_for_backpressure_(false)
    , in_close_(false) {
    if (loop != nullptr) {
        channel_ = std::make_unique<Channel>(connfd, loop);
        channel_->set_read_callback(std::bind(&TcpConnection::HandleMessage, this));
        channel_->set_write_callback(std::bind(&TcpConnection::HandleWrite, this));
    }
    read_buf_ = std::make_unique<Buffer>();
    send_buf_ = std::make_unique<Buffer>();
}

TcpConnection::~TcpConnection() {
    DropFileSend();
    if (connfd_ >= 0) {
        // 接收缓冲里还有客户端的移动包时，直接 close 会发 RST，
        // 对端看到「远程主机强迫关闭」后就不再发 Move。
        char dump[4096];
        while (true) {
            const ssize_t n = ::read(connfd_, dump, sizeof(dump));
            if (n > 0)
                continue;
            if (n < 0 && errno == EINTR)
                continue;
            break;
        }
        ::shutdown(connfd_, SHUT_WR);
        ::close(connfd_);
        connfd_ = -1;
    }
}

void TcpConnection::ConnectionEstablished() {
    state_ = ConnectionState::Connected;
    int nodelay = 1;
    ::setsockopt(connfd_, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    // 每个连接最多积 16KB 还没交给网卡的数据。默认发送缓冲能涨到数 MB，
    // 305 条连接一起重传时会把出网打满，Cursor 的远程连接一起被挤掉。
#ifndef TCP_NOTSENT_LOWAT
#define TCP_NOTSENT_LOWAT 25
#endif
    int lowat = 16 * 1024;
    ::setsockopt(connfd_, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &lowat, sizeof(lowat));
    int snd = 0;
    socklen_t snd_len = sizeof(snd);
    if (::getsockopt(connfd_, SOL_SOCKET, SO_SNDBUF, &snd, &snd_len) == 0 && snd > 64 * 1024) {
        int cap = 32 * 1024;
        ::setsockopt(connfd_, SOL_SOCKET, SO_SNDBUF, &cap, sizeof(cap));
    }
    channel_->Tie(shared_from_this());
    // 先跑 on_connect_（限流/摘流可能立刻 HandleClose）。未通过时不要
    // EnableRead：限流洪泛下 Channel 进 epoll 再关，会 SIGSEGV。
    if (on_connect_)
        on_connect_(shared_from_this());
    if (state_ != ConnectionState::Connected)
        return;
    // 水平触发。EPOLLET 在「write 返回 EAGAIN 之后、注册 EPOLLOUT 之前窗口又打开」
    // 时不会再通知，send_buf 里的 EnterMapRsp 会一直留到关闭，关闭时若接收缓冲还有
    // 客户端后续请求，close() 会发 RST。
    channel_->EnableRead();
}

void TcpConnection::ConnectionDestructor() {
    proto_stream_.clear();
    if (read_buf_)
        read_buf_->RetrieveAll();
    if (send_buf_)
        send_buf_->RetrieveAll();
    if (!channel_ || !channel_->IsInEpoll())
        return;
    channel_->DisableAll();
    loop_->DeleteChannel(channel_.get());
}

void TcpConnection::set_connection_callback(
    std::function<void(const std::shared_ptr<TcpConnection> &)> fn) {
    on_connect_ = std::move(fn);
}
void TcpConnection::set_close_callback(
    std::function<void(const std::shared_ptr<TcpConnection> &)> fn) {
    on_close_ = std::move(fn);
}
void TcpConnection::set_message_callback(
    std::function<void(const std::shared_ptr<TcpConnection> &)> fn) {
    on_message_ = std::move(fn);
}
void TcpConnection::set_drain_callback(std::function<void()> fn) { on_drain_ = std::move(fn); }

void TcpConnection::HandleClose() {
    if (state_ == ConnectionState::Disconected || in_close_)
        return;
    FlushSmallPush();
    ParkProbe::EndEpisode(connid_);
    in_close_ = true;
    DropFileSend();
    // 持有 self，避免 on_close_ 链路里最后一次 shared_ptr 释放导致中途析构。
    const auto self = shared_from_this();
    // 先摘掉 epoll 兴趣，避免同一轮 EPOLLIN|EPOLLOUT 在读关闭后再进写回调。
    if (channel_)
        channel_->DisableAll();

    // 尽力冲一次发送队列；关闭路径禁止再递归进 HandleClose。
    FlushSendBufBestEffort();
    if (send_buf_ && send_buf_->readablebytes() > 0) {
        LOG_WARN << "TcpConnection close drops unsent id#" << connid_
                 << " bytes=" << send_buf_->readablebytes();
        send_buf_->RetrieveAll();
    }
    if (connfd_ >= 0) {
        char dump[4096];
        while (true) {
            const ssize_t n = ::read(connfd_, dump, sizeof(dump));
            if (n > 0)
                continue;
            if (n < 0 && errno == EINTR)
                continue;
            break;
        }
    }
    state_ = ConnectionState::Disconected;
    proto_stream_.clear();
    if (on_close_)
        on_close_(self);
}

void TcpConnection::CloseForBackpressure(const char *reason) {
    force_closed_for_backpressure_ = true;
    LOG_WARN << "TcpConnection close for backpressure id#" << connid_ << " fd#" << connfd_ << " "
             << (reason ? reason : "");
    HandleClose();
}

void TcpConnection::HandleMessage() {
    if (state_ != ConnectionState::Connected || in_close_)
        return;
    Read();
    if (state_ != ConnectionState::Connected || in_close_)
        return;
    if (on_message_)
        on_message_(shared_from_this());
}

void TcpConnection::HandleWrite() {
    if (state_ != ConnectionState::Connected || in_close_)
        return;
    WriteNonBlocking();
    if (state_ != ConnectionState::Connected || in_close_)
        return;
    if (file_send_fd_ >= 0)
        ContinueFileSend();
}

EventLoop *TcpConnection::loop() const { return loop_; }
int TcpConnection::fd() const { return connfd_; }
int TcpConnection::unsent_bytes() const { return UnsentBytes(); }
uint64_t TcpConnection::id() const { return connid_; }
TcpConnection::ConnectionState TcpConnection::state() const { return state_; }
Buffer *TcpConnection::read_buf() { return read_buf_.get(); }
Buffer *TcpConnection::send_buf() { return send_buf_.get(); }

std::string TcpConnection::CopySendBuf() {
    if (!send_buf_)
        return {};
    return send_buf_->PeekAllAsString();
}

void TcpConnection::ReplaceSendBuf(const std::string &bytes) {
    if (!send_buf_)
        return;
    send_buf_->RetrieveAll();
    if (!bytes.empty())
        send_buf_->Append(bytes);
    send_partial_prefix_ = 0;
    partial_is_control_ = false;
    control_run_ = 0;
    control_hold_end_ = 0;
    send_hold_move_ = false;
    send_move_hold_off_ = 0;
}

size_t TcpConnection::send_partial_prefix() const { return send_partial_prefix_; }

size_t TcpConnection::control_run() const { return control_run_; }

size_t TcpConnection::control_hold_end() const { return control_hold_end_; }

void TcpConnection::RefreshControlHoldEnd() {
    if (!send_buf_ || send_buf_->readablebytes() <= 0) {
        send_partial_prefix_ = 0;
        partial_is_control_ = false;
        control_run_ = 0;
        control_hold_end_ = 0;
        return;
    }
    if (send_partial_prefix_ == 0)
        partial_is_control_ = false;
    if (control_run_ == 0 && !partial_is_control_) {
        control_hold_end_ = 0;
        return;
    }
    // 半帧前缀在前，完整控制帧紧跟其后。两段字节不重叠，结束位置只加一次。
    size_t end = send_partial_prefix_ + control_run_;
    const size_t queued = static_cast<size_t>(send_buf_->readablebytes());
    if (end > queued)
        end = queued;
    control_hold_end_ = end;
}

void TcpConnection::ReplaceQueuedAfterPrefix(const std::string &queued) {
    if (!send_buf_)
        return;
    const std::string raw = send_buf_->PeekAllAsString();
    const size_t prefix = std::min(send_partial_prefix_, raw.size());
    std::string next;
    next.reserve(prefix + queued.size());
    next.append(raw.data(), prefix);
    next.append(queued);
    send_buf_->RetrieveAll();
    if (!next.empty())
        send_buf_->Append(next);
    send_partial_prefix_ = prefix;
    if (prefix == 0)
        partial_is_control_ = false;
    if (control_run_ > queued.size())
        control_run_ = queued.size();
    send_hold_move_ = false;
    send_move_hold_off_ = 0;
    send_move_sticky_ = false;
    send_hold_since_ms_ = 0;
    if (move_commit_pending_)
        FinishMoveCommit(false);
    const int queued_n = send_buf_->readablebytes();
    if (queued_n <= 0)
        control_hold_end_ = 0;
    else if (control_hold_end_ > static_cast<size_t>(queued_n))
        control_hold_end_ = static_cast<size_t>(queued_n);
    if (send_buf_->readablebytes() == 0) {
        send_partial_prefix_ = 0;
        partial_is_control_ = false;
        control_run_ = 0;
        control_hold_end_ = 0;
    } else {
        RefreshControlHoldEnd();
    }
}

void TcpConnection::ConsumeSendPrefix(int n) {
    if (n <= 0 || send_partial_prefix_ == 0)
        return;
    if (static_cast<size_t>(n) >= send_partial_prefix_)
        send_partial_prefix_ = 0;
    else
        send_partial_prefix_ -= static_cast<size_t>(n);
}

void TcpConnection::NoteWriteConsumed(const char *data, size_t data_len, size_t written) {
    if (!data || written == 0 || written >= data_len) {
        send_partial_prefix_ = 0;
        return;
    }
    const size_t prefix = std::min(send_partial_prefix_, data_len);
    if (written < prefix) {
        send_partial_prefix_ = prefix - written;
        return;
    }
    size_t into = written - prefix;
    size_t off = prefix;
    while (into > 0 && off + 4 <= data_len) {
        uint32_t be = 0;
        std::memcpy(&be, data + off, 4);
        const uint32_t flen = ntohl(be);
        if (flen == 0 || flen > 16u * 1024u * 1024u) {
            send_partial_prefix_ = 0;
            return;
        }
        const size_t frame = static_cast<size_t>(4u + flen);
        const size_t have = data_len - off;
        if (into < frame && into < have) {
            send_partial_prefix_ = std::min(frame, have) - into;
            return;
        }
        if (have < frame) {
            send_partial_prefix_ = into < have ? have - into : 0;
            return;
        }
        into -= frame;
        off += frame;
    }
    send_partial_prefix_ = 0;
}

int TcpConnection::UnsentBytes() const {
    int n = 0;
    if (connfd_ < 0)
        return 0;
    // 只要还没写进内核发送队列的字节。TIOCOUTQ 把已经在路上的未确认字节也算进去，
    // 链路本身有几十 KB 在飞时会把后续移动全部丢掉。
    if (::ioctl(connfd_, SIOCOUTQNSD, &n) != 0 || n < 0)
        return 0;
    return n;
}
std::string &TcpConnection::proto_stream() { return proto_stream_; }
void TcpConnection::set_max_read_buf_bytes(size_t n) { max_read_buf_bytes_ = n; }
void TcpConnection::set_max_send_buf_bytes(size_t n) { max_send_buf_bytes_ = n; }
size_t TcpConnection::max_read_buf_bytes() const { return max_read_buf_bytes_; }
size_t TcpConnection::max_send_buf_bytes() const { return max_send_buf_bytes_; }
bool TcpConnection::force_closed_for_backpressure() const { return force_closed_for_backpressure_; }
bool TcpConnection::IsWriting() const { return channel_ && channel_->IsWriting(); }

void TcpConnection::Send(const std::string &msg) { Send(msg.data(), static_cast<int>(msg.size())); }

void TcpConnection::Send(const char *msg) { Send(msg, static_cast<int>(strlen(msg))); }

void TcpConnection::Send(const char *msg, int len) {
    FlushSmallPush();
    (void)SendInternal(msg, len, false);
}

// TCP_CORK 只合并同一 socket 的内核发送，不拼接应用层缓冲。
// 准入、部分写、字节记账及回调均逐帧走原路径；定时器只解除合包，不补发。
void TcpConnection::FlushSmallPush() {
    if (!corked_push_bytes_)
        return;
    const int off = 0;
    if (connfd_ >= 0 && ::setsockopt(connfd_, IPPROTO_TCP, TCP_CORK, &off, sizeof(off)) != 0 &&
        state_ == ConnectionState::Connected) {
        // 保留标记，下次控制帧进入时仍可再次解除。
        LOG_WARN << "TCP_CORK release failed conn#" << connid_ << " errno=" << errno;
        return;
    }
    corked_push_bytes_ = 0;
}

bool TcpConnection::TrySendSmallPush(const std::string &msg) {
    if (msg.empty() || msg.size() > 512 || !loop_ ||
        state_ != ConnectionState::Connected || in_close_ || !send_buf_ ||
        send_buf_->readablebytes() || send_hold_move_ || weak_from_this().expired() || !SmallPushBatchEnabled())
        return TrySend(msg);

    if (corked_push_bytes_ + msg.size() > 1400)
        FlushSmallPush();
    if (!corked_push_bytes_) {
        const int on = 1;
        if (::setsockopt(connfd_, IPPROTO_TCP, TCP_CORK, &on, sizeof(on)) != 0)
            return TrySend(msg);
    }
    corked_push_bytes_ += msg.size();
    if (!push_timer_armed_) {
        push_timer_armed_ = true;
        // 首帧起算，后续帧不延长窗口。控制帧提前冲刷后，原定时器仍可缩短下一组窗口。
        loop_->RunAfter(0.001, [weak = weak_from_this()] {
            if (auto live = weak.lock()) {
                live->push_timer_armed_ = false;
                live->FlushSmallPush();
            }
        });
    }
    outbound_cls_ = static_cast<int>(OutboundClass::Reliable);
    const bool ok = SendInternal(msg.data(), static_cast<int>(msg.size()), true);
    if (!ok || corked_push_bytes_ >= 1400 || send_buf_->readablebytes())
        FlushSmallPush();
    return ok;
}

bool TcpConnection::TrySend(const std::string &msg) {
    return TrySend(msg.data(), static_cast<int>(msg.size()));
}

bool TcpConnection::TrySend(const char *msg, int len) {
    FlushSmallPush();
    outbound_cls_ = static_cast<int>(OutboundClass::Reliable);
    if (DeferBulkWhileKernelParked(send_hold_move_ && UnsentBytes() > kLatestMoveKernelBudget, len))
        return send_pressure::Refuse(send_pressure::ParkedBulk);
    return SendInternal(msg, len, true);
}

bool TcpConnection::TrySendUrgent(const std::string &msg) {
    return TrySendUrgent(msg.data(), static_cast<int>(msg.size()));
}

bool TcpConnection::TrySendUrgent(const char *msg, int len) {
    FlushSmallPush();
    outbound_cls_ = static_cast<int>(OutboundClass::Snapshot);
    if (DeferBulkWhileKernelParked(send_hold_move_ && UnsentBytes() > kLatestMoveKernelBudget, len))
        return send_pressure::Refuse(send_pressure::ParkedBulk);
    // soft_drop=true 且 urgent：SendInternal 用 90% 水位。
    return SendInternal(msg, len, true, true);
}

TcpConnection::ControlSendResult TcpConnection::TrySendControl(const std::string &msg,
                                                               bool over_cap) {
    return TrySendControl(msg.data(), static_cast<int>(msg.size()), over_cap, {});
}

TcpConnection::ControlSendResult
TcpConnection::TrySendControl(const std::string &msg, bool over_cap,
                              const std::vector<uint64_t> &strip_entities) {
    return TrySendControl(msg.data(), static_cast<int>(msg.size()), over_cap, strip_entities);
}

void TcpConnection::InstallSendBufV2Callback() {
    send_v2_.SetCallback([this](std::vector<SendBufV2::Stamp> stamps, bool committed) {
        if (committed)
            return;
        std::vector<LatestMoveAck> ents;
        ents.reserve(stamps.size());
        for (const auto &st : stamps) {
            LatestMoveAck ack;
            ack.entity_id = st.entity_id;
            ack.state_seq = st.state_seq;
            ents.push_back(ack);
        }
        if (move_commit_cb_)
            move_commit_cb_(std::move(ents), false, 0);
    });
}

TcpConnection::ControlSendResult TcpConnection::TrySendControl(const char *msg, int len,
                                                               bool over_cap) {
    return TrySendControl(msg, len, over_cap, {});
}

TcpConnection::ControlSendResult
TcpConnection::TrySendControl(const char *msg, int len, bool over_cap,
                              const std::vector<uint64_t> &strip_entities) {
    FlushSmallPush();
    outbound_cls_ = static_cast<int>(OutboundClass::Control);
    if (state_ != ConnectionState::Connected || in_close_ || !channel_ || !msg || len < 0)
        return Closed;
    if (SendBufV2Enabled()) {
        InstallSendBufV2Callback();
        if (move_frame_stripper_ && !strip_entities.empty() && !MoveBytesAlreadyEntered()) {
            auto piece = send_v2_.DetachMove();
            if (!piece.frame.empty()) {
                std::string rewritten;
                bool empty = false;
                int removed = 0;
                if (move_frame_stripper_(piece.frame, strip_entities, &rewritten, &empty,
                                         &removed) &&
                    removed > 0) {
                    std::unordered_set<uint64_t> drop(strip_entities.begin(), strip_entities.end());
                    std::vector<SendBufV2::Stamp> kept;
                    std::vector<LatestMoveAck> dropped_acks;
                    for (const auto &st : piece.stamps) {
                        if (drop.count(st.entity_id) != 0) {
                            LatestMoveAck ack;
                            ack.entity_id = st.entity_id;
                            ack.state_seq = st.state_seq;
                            dropped_acks.push_back(ack);
                        } else {
                            kept.push_back(st);
                        }
                    }
                    if (move_commit_cb_ && !dropped_acks.empty())
                        move_commit_cb_(std::move(dropped_acks), false, 0);
                    if (!empty)
                        send_v2_.SetMove(rewritten, std::move(kept));
                } else {
                    send_v2_.SetMove(piece.frame, std::move(piece.stamps));
                }
            }
        }
        bool strip_buffered = false;
        if (!strip_entities.empty() && move_commit_pending_ && !MoveBytesAlreadyEntered() &&
            !send_move_sticky_) {
            for (uint64_t id : strip_entities) {
                for (const auto &ack : move_commit_entities_) {
                    if (ack.entity_id == id)
                        strip_buffered = true;
                }
            }
        }
        if (strip_buffered)
            ReleaseStuckMove();
        send_v2_.PushControl(std::string(msg, static_cast<size_t>(len)), strip_entities);
        if (!FlushSendBufV2(UnsentBytes() <= kLatestMoveKernelBudget))
            return state_ == ConnectionState::Connected ? Blocked : Closed;
        if (!send_buf_ || send_buf_->readablebytes() == 0)
            return WrittenDirect;
        return Buffered;
    }
    if (!SendInternal(msg, len, true, true, true, false, over_cap)) {
        if (state_ != ConnectionState::Connected || in_close_)
            return Closed;
        return Blocked;
    }
    if (!send_buf_ || send_buf_->readablebytes() == 0) {
        control_hold_end_ = 0;
        partial_is_control_ = false;
        return WrittenDirect;
    }
    RefreshControlHoldEnd();
    // 已经按 control_run_ 排进发送流。缓冲里还有控制字节也继续接受下一条。
    return control_hold_end_ > 0 ? Buffered : WrittenDirect;
}

bool TcpConnection::move_parked_on_kernel_queue() const {
    return send_hold_move_ && UnsentBytes() > kLatestMoveKernelBudget;
}

bool TcpConnection::TrySendLatestMove(const std::string &msg) { return TrySendLatestMove(msg, {}); }

void TcpConnection::SetReadEnabled(bool on) {
    if (!channel_ || state_ != ConnectionState::Connected || in_close_)
        return;
    if (on) {
        if (!channel_->IsReading())
            channel_->EnableRead();
        read_paused_ = false;
    } else if (!read_paused_) {
        channel_->DisableRead();
        read_paused_ = true;
        read_pause_since_ms_ = HoldNowMs();
        ServerStats::gateway_read_pause.fetch_add(1, std::memory_order_relaxed);
    }
}

int64_t TcpConnection::EndReadPause(int64_t now_ms) {
    if (!read_paused_)
        return 0;
    const int64_t credit = read_pause_since_ms_ > 0 && now_ms > read_pause_since_ms_
                               ? now_ms - read_pause_since_ms_
                               : 0;
    read_pause_since_ms_ = 0;
    SetReadEnabled(true);
    if (credit > 0)
        ServerStats::gateway_read_pause_ms.fetch_add(static_cast<uint64_t>(credit),
                                                     std::memory_order_relaxed);
    return credit;
}

int64_t TcpConnection::ReadPauseAgeMs(int64_t now_ms) const {
    if (!read_paused_ || read_pause_since_ms_ <= 0 || now_ms < read_pause_since_ms_)
        return 0;
    return now_ms - read_pause_since_ms_;
}

bool TcpConnection::MoveBytesAlreadyEntered() const {
    return move_commit_pending_ && move_commit_bytes_ > 0 && move_commit_left_ < move_commit_bytes_;
}

bool TcpConnection::FlushSendBufV2(bool include_move) {
    if (flushing_v2_)
        return true;
    if (state_ != ConnectionState::Connected || in_close_ || !send_buf_)
        return false;
    // A 还没写完时，B 和 C 留在槽里，避免插进半帧中间。
    if (send_partial_prefix_ > 0 || send_move_sticky_ || MoveBytesAlreadyEntered())
        return true;
    flushing_v2_ = true;
    struct FlagGuard {
        bool *flag;
        ~FlagGuard() { *flag = false; }
    } guard{&flushing_v2_};

    if (move_commit_pending_)
        ReleaseStuckMove();

    const std::string control = send_v2_.Take(false);
    SendBufV2::MovePiece piece;
    if (include_move)
        piece = send_v2_.DetachMove();
    if (control.empty() && piece.frame.empty()) {
        if (send_v2_.has_move()) {
            send_hold_move_ = true;
            if (send_hold_since_ms_ == 0)
                send_hold_since_ms_ = HoldNowMs();
            ArmParkedMoveRetry();
        }
        return true;
    }
    bool ok = true;
    if (!control.empty())
        ok = SendInternal(control.data(), static_cast<int>(control.size()), true, false, true, true,
                          true);
    if (!ok)
        return false;
    if (piece.frame.empty()) {
        if (send_v2_.has_move()) {
            send_hold_move_ = true;
            if (send_hold_since_ms_ == 0)
                send_hold_since_ms_ = HoldNowMs();
            ArmParkedMoveRetry();
        }
        return true;
    }
    if (move_commit_pending_)
        FinishMoveCommit(false);
    move_commit_entities_.clear();
    move_commit_entities_.reserve(piece.stamps.size());
    for (const auto &st : piece.stamps) {
        LatestMoveAck ack;
        ack.entity_id = st.entity_id;
        ack.state_seq = st.state_seq;
        move_commit_entities_.push_back(ack);
    }
    move_commit_pending_ = !move_commit_entities_.empty();
    move_commit_bytes_ = static_cast<int>(piece.frame.size());
    move_commit_skip_ = static_cast<size_t>(send_buf_->readablebytes());
    move_commit_left_ = move_commit_bytes_;
    ok = SendInternal(piece.frame.data(), move_commit_bytes_, true, false, false, true);
    if (!ok && move_commit_pending_ && move_commit_left_ >= move_commit_bytes_) {
        FinishMoveCommit(false);
        return false;
    }
    if (move_commit_pending_ && move_commit_left_ <= 0)
        FinishMoveCommit(true);
    else if (move_commit_pending_ && send_buf_->readablebytes() == 0)
        FinishMoveCommit(true);
    else if (send_buf_->readablebytes() > 0 && move_commit_bytes_ > 0 &&
             move_commit_left_ >= move_commit_bytes_) {
        send_hold_move_ = true;
        send_move_hold_off_ =
            std::min(move_commit_skip_, static_cast<size_t>(send_buf_->readablebytes()));
        if (send_hold_since_ms_ == 0)
            send_hold_since_ms_ = HoldNowMs();
        ArmParkedMoveRetry();
    }
    return ok;
}

void TcpConnection::set_latest_move_commit_callback(
    std::function<void(std::vector<LatestMoveAck>, bool committed, int frame_bytes)> cb) {
    move_commit_cb_ = std::move(cb);
}

void TcpConnection::FinishMoveCommit(bool committed) {
    if (!move_commit_pending_)
        return;
    move_commit_pending_ = false;
    move_commit_skip_ = 0;
    move_commit_left_ = 0;
    int bytes = move_commit_bytes_;
    move_commit_bytes_ = 0;
    if (!committed && !commit_penalize_)
        bytes = -1;
    if (committed)
        ParkProbe::EndEpisode(connid_);
    // admitted 只在「确认进内核」后累加。压测时若帧一直停放并被换掉，FinishMoveCommit(true)
    // 可能长期不触发，于是 tx_frames（接受进连接时记账）涨而 admitted 为 0——这是口径差异。
    // 无回调时补记，避免钩子丢失时指标永久为 0；有回调则由 NoteKernelWrite 记账，避免双计。
    if (committed && bytes > 0 && !move_commit_cb_) {
        constexpr int kHdr = 66;
        ServerStats::egress_admitted_bytes.fetch_add(static_cast<uint64_t>(bytes + kHdr),
                                                     std::memory_order_relaxed);
        ServerStats::egress_move_wire_bytes.fetch_add(static_cast<uint64_t>(bytes + kHdr),
                                                      std::memory_order_relaxed);
    }
    std::vector<LatestMoveAck> ents;
    ents.swap(move_commit_entities_);
    if (move_commit_cb_)
        move_commit_cb_(std::move(ents), committed, bytes);
}

void TcpConnection::AccountMoveBytesWritten(int n) {
    if (!move_commit_pending_ || n <= 0 || move_commit_left_ <= 0)
        return;
    if (static_cast<size_t>(n) <= move_commit_skip_) {
        move_commit_skip_ -= static_cast<size_t>(n);
        return;
    }
    const int into = n - static_cast<int>(move_commit_skip_);
    move_commit_skip_ = 0;
    move_commit_left_ -= into;
    if (move_commit_left_ <= 0)
        FinishMoveCommit(true);
}

int64_t TcpConnection::parked_move_age_ms() const {
    if (send_hold_since_ms_ <= 0)
        return 0;
    const int64_t age = HoldNowMs() - send_hold_since_ms_;
    return age > 0 ? age : 0;
}

void TcpConnection::ReleaseStuckMove() {
    if (!send_buf_)
        return;
    // 这一帧已经有字节进了内核，剩下的半帧不能截断。
    if (move_commit_pending_ && move_commit_bytes_ > 0 && move_commit_left_ < move_commit_bytes_)
        return;
    if (!send_hold_move_ && !send_move_sticky_ && !move_commit_pending_)
        return;
    const std::string raw = send_buf_->PeekAllAsString();
    const size_t prefix = std::min(send_partial_prefix_, raw.size());
    size_t keep_n = prefix;
    if (send_hold_move_)
        keep_n = std::min(send_move_hold_off_, raw.size());
    else if (move_commit_pending_)
        keep_n = std::min(move_commit_skip_, raw.size());
    if (keep_n < prefix)
        keep_n = prefix;
    std::string keep;
    if (keep_n > prefix)
        keep.assign(raw.data() + prefix, keep_n - prefix);
    send_hold_move_ = false;
    send_move_sticky_ = false;
    send_hold_since_ms_ = 0;
    send_move_hold_off_ = 0;
    ReplaceQueuedAfterPrefix(keep);
    if (commit_penalize_)
        ParkProbe::EndEpisode(connid_);
    else
        ParkProbe::EndFrame(connid_);
    if (move_commit_pending_)
        FinishMoveCommit(false);
}

void TcpConnection::ReleaseParkedMoveForSwap() {
    commit_penalize_ = false;
    ReleaseStuckMove();
    commit_penalize_ = true;
}

void TcpConnection::NoteParkSample() {
    if (!send_hold_move_)
        return;
    ParkProbe::Sample(connid_, connfd_, HoldNowMs());
}

bool TcpConnection::TrySendLatestMove(const std::string &msg,
                                      const std::vector<LatestMoveAck> &acks) {
    FlushSmallPush();
    outbound_cls_ = static_cast<int>(OutboundClass::Move);
    if (state_ != ConnectionState::Connected || in_close_ || !send_buf_ || msg.empty())
        return false;
    if (SendBufV2Enabled()) {
        InstallSendBufV2Callback();
        std::vector<SendBufV2::Stamp> stamps;
        stamps.reserve(acks.size());
        for (const auto &ack : acks)
            stamps.push_back(SendBufV2::Stamp{ack.entity_id, ack.state_seq});
        send_v2_.SetMove(msg, std::move(stamps));
        return FlushSendBufV2(UnsentBytes() <= kLatestMoveKernelBudget);
    }
    const int queued = send_buf_->readablebytes();
    // 非移动数据已经堆过 64KB，这一帧先不追加。调用方留着位置，200ms 后再试。
    if (queued > 64 * 1024)
        return false;
    if (move_commit_pending_)
        FinishMoveCommit(false);
    move_commit_entities_ = acks;
    move_commit_pending_ = !acks.empty();
    move_commit_bytes_ = static_cast<int>(msg.size());
    move_commit_skip_ = 0;
    move_commit_left_ = 0;
    // 调用方已经清掉缓冲里的旧移动帧。内核里还有没送出的字节时，不要再 write：
    // 回包插不到已经进内核的字节前面，客户端会一直读旧坐标，步子越来越慢直到停下。
    // 这一帧留在缓冲末尾。连接还在重传时可以换成更新的位置；交给写路径之后不能再删。
    if (UnsentBytes() > kLatestMoveKernelBudget) {
        send_buf_->Append(msg);
        ParkProbe::BeginFrame(connid_, HoldNowMs());
        ParkProbe::AddApp(connid_, static_cast<int>(OutboundClass::Move),
                          static_cast<int>(msg.size()));
        send_move_hold_off_ = static_cast<size_t>(queued);
        send_hold_move_ = true;
        if (send_hold_since_ms_ == 0)
            send_hold_since_ms_ = HoldNowMs();
        move_commit_skip_ = static_cast<size_t>(queued);
        move_commit_left_ = static_cast<int>(msg.size());
        // 移动帧前面若还有回包，注册写事件把回包送走；只剩移动帧时不注册，避免空转。
        ArmWriteIfNeeded();
        ArmParkedMoveRetry();
        return true;
    }
    send_hold_move_ = false;
    send_move_hold_off_ = 0;
    send_hold_since_ms_ = 0;
    move_commit_skip_ = static_cast<size_t>(queued);
    move_commit_left_ = static_cast<int>(msg.size());
    const bool ok =
        SendInternal(msg.data(), static_cast<int>(msg.size()), true, false, false, true);
    if (!ok) {
        FinishMoveCommit(false);
        return false;
    }
    if (move_commit_pending_ && move_commit_left_ <= 0)
        FinishMoveCommit(true);
    else if (move_commit_pending_ && (!send_buf_ || send_buf_->readablebytes() == 0))
        FinishMoveCommit(true);
    else if (send_buf_ && send_buf_->readablebytes() > 0 && move_commit_bytes_ > 0 &&
             move_commit_left_ >= move_commit_bytes_) {
        // write 一个字节都没收下。帧整段还在应用缓冲里，和主动停放是同一种状态。
        send_hold_move_ = true;
        ParkProbe::BeginFrame(connid_, HoldNowMs());
        send_move_hold_off_ =
            std::min(move_commit_skip_, static_cast<size_t>(send_buf_->readablebytes()));
        if (send_hold_since_ms_ == 0)
            send_hold_since_ms_ = HoldNowMs();
        ArmParkedMoveRetry();
    }
    return true;
}

bool TcpConnection::SendInternal(const char *msg, int len, bool soft_drop, bool urgent,
                                 bool control, bool ignore_unsent_cap, bool control_over_cap) {
    if (state_ != ConnectionState::Connected || in_close_ || !channel_ || !msg || len < 0)
        return false;

    // 心跳和请求回包插到已经排好的 MOVE 前面，但要排在更早的回包后面。
    // 已经写进内核的字节挪不走。应用缓冲开头若是半帧，必须先把这半帧写完。
    // 缓冲里的非移动数据超过上限时，这一帧先不写进缓冲，由调用方排队，不能静默丢掉。
    // 已经交给写路径的移动帧留在末尾。回包始终插在它前面，不能因为这帧还没进内核就把回包拒到队列里。
    const int control_cap = control_over_cap ? (256 * 1024) : (64 * 1024);
    if (control && send_buf_ && send_buf_->readablebytes() > control_cap)
        return send_pressure::Refuse(send_pressure::ControlCap);

    if (control && send_buf_ && send_buf_->readablebytes() > 0 && len > 0) {
        const std::string raw = send_buf_->PeekAllAsString();
        const size_t prefix = std::min(send_partial_prefix_, raw.size());
        size_t insert_at = prefix + control_run_;
        if (insert_at > raw.size())
            insert_at = raw.size();
        std::string next;
        next.reserve(raw.size() + static_cast<size_t>(len));
        next.append(raw.data(), insert_at);
        next.append(msg, static_cast<size_t>(len));
        next.append(raw.data() + insert_at, raw.size() - insert_at);
        send_buf_->RetrieveAll();
        send_buf_->Append(next);
        ParkProbe::AddApp(connid_, outbound_cls_, len);
        control_run_ += static_cast<size_t>(len);
        if ((send_hold_move_ || send_move_sticky_) && send_move_hold_off_ >= insert_at)
            send_move_hold_off_ += static_cast<size_t>(len);
        if (move_commit_pending_ && move_commit_skip_ >= insert_at)
            move_commit_skip_ += static_cast<size_t>(len);
        WriteNonBlocking();
        ArmWriteIfNeeded();
        return true;
    }

    // 移动包只看「还没离开本机的字节」：内核未发送队列 + 本连接缓冲。
    // 超过水位直接丢掉这一帧。已经在路上的未确认字节不占这个水位。
    // 最新位置由 TrySendLatestMove 在内核未发送字节还多时先压住，不在这里按 32KB 整帧丢掉。
    // 应用缓冲里的非移动数据已经超过 64KB 时不再追加。
    if (!control && soft_drop && send_buf_) {
        if (ignore_unsent_cap) {
            if (send_buf_->readablebytes() > 64 * 1024)
                return send_pressure::Refuse(send_pressure::MoveCap);
        } else {
            const int pending = UnsentBytes() + send_buf_->readablebytes();
            if (!ShouldAcceptSoftPush(pending, len, urgent))
                return send_pressure::Refuse(urgent ? send_pressure::UrgentCap : send_pressure::NormalCap);
        }
    }

    int remaining = len;
    int send_size = 0;

    if (send_buf_->readablebytes() == 0) {
        send_size = static_cast<int>(::write(connfd_, msg, static_cast<size_t>(len)));
        if (send_size >= 0) {
            remaining -= send_size;
            AccountMoveBytesWritten(send_size);
            if (send_size > 0)
                ParkProbe::AddKernel(connid_, outbound_cls_, send_size);
        } else if (errno == EINTR) {
            send_size = 0;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            send_size = 0;
        } else {
            LOG_ERROR << "TcpConnection::Send write error id#" << connid_;
            HandleClose();
            return send_pressure::Refuse(send_pressure::WriteError);
        }
    }

    if (remaining > 0) {
        // 普通可丢帧 50%；ENTER/LEAVE 等 urgent 用 90%；心跳 control 用满缓冲。都不 Hard Close。
        size_t limit = max_send_buf_bytes_;
        if (soft_drop && !control) {
            limit = urgent ? (max_send_buf_bytes_ - max_send_buf_bytes_ / 10)
                           : (max_send_buf_bytes_ / 2);
        }
        if (static_cast<size_t>(send_buf_->readablebytes()) + static_cast<size_t>(remaining) >
            limit) {
            // 软丢和最新移动都不关连接。人还在图上时拆连接，客户端就停在最后一帧。
            if (soft_drop || ignore_unsent_cap)
                return send_pressure::Refuse(send_pressure::BufferLimit);
            CloseForBackpressure("send_queue_limit");
            return false;
        }
        const bool was_empty = send_buf_->readablebytes() == 0;
        send_buf_->Append(msg + send_size, remaining);
        ParkProbe::AddApp(connid_, outbound_cls_, remaining);
        // 只有已经把帧头写进内核时，缓冲里剩下的才是半帧。一次都没写出的完整帧
        // 不能算半帧，否则心跳会被插到这整帧后面。
        if (was_empty && send_size > 0) {
            send_partial_prefix_ = static_cast<size_t>(remaining);
            partial_is_control_ = control;
        } else if (control && was_empty && send_size == 0) {
            control_run_ += static_cast<size_t>(remaining);
        }
    }
    if (send_buf_->readablebytes() > 0) {
        WriteNonBlocking();
        ArmWriteIfNeeded();
    } else if (send_size > 0 && on_drain_) {
        // 整帧一次 write 完，缓冲没经过 WriteNonBlocking，慢客户端计时也要看到这次写出。
        on_drain_();
    }
    return true;
}

void TcpConnection::Read() { ReadNonBlocking(); }

void TcpConnection::Write() { WriteNonBlocking(); }

void TcpConnection::ReadNonBlocking() {
    if (state_ != ConnectionState::Connected || in_close_ || connfd_ < 0)
        return;
    int wake_cap = ReadWakeBytesFromEnv();
    if (wake_cap > 1024 * 1024)
        wake_cap = 1024 * 1024;
    int got = 0;
    ServerStats::tcp_read_wakeups.fetch_add(1, std::memory_order_relaxed);
    while (got < wake_cap) {
        const int chunk = std::min(64 * 1024, wake_cap - got);
        read_buf_->EnsureWritableBytes(chunk);
        char extra[64 * 1024];
        iovec iov[2];
        iov[0].iov_base = read_buf_->beginwrite();
        iov[0].iov_len = static_cast<size_t>(chunk);
        iov[1].iov_base = extra;
        iov[1].iov_len = sizeof(extra);
        const ssize_t bytes_read = ::readv(connfd_, iov, 2);
        if (bytes_read > 0) {
            const int into_buf = bytes_read > chunk ? chunk : static_cast<int>(bytes_read);
            read_buf_->HasWritten(into_buf);
            if (bytes_read > chunk)
                read_buf_->Append(extra, static_cast<int>(bytes_read - chunk));
            got += static_cast<int>(bytes_read);
            ServerStats::tcp_read_syscalls.fetch_add(1, std::memory_order_relaxed);
            ServerStats::tcp_read_wake_bytes.fetch_add(static_cast<uint64_t>(bytes_read),
                                                       std::memory_order_relaxed);
            ReadWakeBytesSamples().Add(bytes_read);
            if (static_cast<size_t>(read_buf_->readablebytes()) > max_read_buf_bytes_) {
                CloseForBackpressure("read_buf_limit");
                return;
            }
        } else if (bytes_read == -1 && errno == EINTR) {
            continue;
        } else if (bytes_read == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else if (bytes_read == 0) {
            HandleClose();
            break;
        } else {
            HandleClose();
            break;
        }
    }
}

void TcpConnection::FlushSendBufBestEffort() {
    if (!send_buf_ || connfd_ < 0)
        return;
    while (send_buf_->readablebytes() > 0) {
        const int remaining = send_buf_->readablebytes();
        const ssize_t send_size =
            ::write(connfd_, send_buf_->Peek(), static_cast<size_t>(remaining));
        if (send_size > 0) {
            NoteWriteConsumed(send_buf_->Peek(), static_cast<size_t>(remaining),
                              static_cast<size_t>(send_size));
            send_buf_->Retrieve(static_cast<int>(send_size));
            continue;
        }
        if (send_size == -1 && errno == EINTR)
            continue;
        // EAGAIN / 硬错误：关闭路径不再递归 HandleClose，由调用方丢弃剩余字节。
        break;
    }
}

void TcpConnection::WriteNonBlocking() {
    // 把 send_buf_ 写进内核。移动帧被停放且前面还有回包时，只写前面的字节。
    // 控制字节写完就停，剩下的移动帧留到后面的轮次。已经开始进内核的半帧不受这条限制。
    if (!send_buf_ || !channel_ || state_ == ConnectionState::Disconected || in_close_)
        return;
    const int before = send_buf_->readablebytes();
    bool control_released = false;
    while (send_buf_->readablebytes() > 0) {
        int writable = send_buf_->readablebytes();
        bool hold_limit = false;
        if (send_hold_move_ && UnsentBytes() > kLatestMoveKernelBudget) {
            const size_t front = std::min(send_move_hold_off_, static_cast<size_t>(writable));
            // 前面没有回包或半帧时，最新移动先留着，等内核队列掉下来再写。
            if (front == 0)
                break;
            writable = static_cast<int>(front);
            hold_limit = true;
        }
        const ssize_t send_size =
            ::write(connfd_, send_buf_->Peek(), static_cast<size_t>(writable));
        if (send_size > 0) {
            const size_t old_prefix = send_partial_prefix_;
            const size_t old_run = control_run_;
            const size_t old_hold = control_hold_end_;
            NoteWriteConsumed(send_buf_->Peek(), static_cast<size_t>(send_buf_->readablebytes()),
                              static_cast<size_t>(send_size));
            if (old_run > 0 && static_cast<size_t>(send_size) > old_prefix) {
                const size_t into = static_cast<size_t>(send_size) - old_prefix;
                const size_t consumed = std::min(old_run, into);
                size_t run_left = old_run - consumed;
                // 没写完的那一截被记进半帧前缀。它原来也在 control_run_ 里，这里减掉，避免结束位置加两次。
                if (send_partial_prefix_ > 0 && run_left > 0 && into < old_run) {
                    const size_t overlap = std::min(send_partial_prefix_, run_left);
                    run_left -= overlap;
                    partial_is_control_ = true;
                } else if (send_partial_prefix_ > 0 && into < old_run) {
                    partial_is_control_ = true;
                } else if (send_partial_prefix_ > 0 && into >= old_run) {
                    partial_is_control_ = false;
                } else {
                    partial_is_control_ = false;
                }
                control_run_ = run_left;
            } else if (send_partial_prefix_ == 0) {
                partial_is_control_ = false;
            }
            if (send_move_hold_off_ > 0) {
                if (static_cast<size_t>(send_size) >= send_move_hold_off_)
                    send_move_hold_off_ = 0;
                else
                    send_move_hold_off_ -= static_cast<size_t>(send_size);
            }
            AccountMoveBytesWritten(static_cast<int>(send_size));
            ParkProbe::AppToKernel(connid_, static_cast<int>(send_size));
            if (!hold_limit)
                send_hold_move_ = false;
            send_buf_->Retrieve(static_cast<int>(send_size));
            RefreshControlHoldEnd();
            // 控制字节离开应用缓冲就结束等待，不等后面的 MOVE 写出。
            // 已经提交的移动帧除外：同一轮把这帧也写出去，不能等下一轮回包再插到它前面。
            if (old_hold > 0 && control_hold_end_ == 0)
                control_released = true;
            if (control_released && send_buf_->readablebytes() > 0 && !send_move_sticky_)
                break;
            if (hold_limit)
                break;
            continue;
        }
        if (send_size == -1 && errno == EINTR)
            continue;
        if (send_size == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            ServerStats::tcp_eagain.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        LOG_ERROR << "TcpConnection::WriteNonBlocking error id#" << connid_;
        ServerStats::tcp_write_error.fetch_add(1, std::memory_order_relaxed);
        HandleClose();
        return;
    }
    {
        const int unsent = UnsentBytes();
        if (unsent > 0) {
            uint64_t prev = ServerStats::tcp_conn_sendq_max.load(std::memory_order_relaxed);
            const uint64_t now = static_cast<uint64_t>(unsent);
            while (now > prev && !ServerStats::tcp_conn_sendq_max.compare_exchange_weak(
                                     prev, now, std::memory_order_relaxed)) {
            }
        }
    }
    const auto notify_drain = [&]() {
        if (!on_drain_ || !send_buf_ || before <= send_buf_->readablebytes())
            return;
        on_drain_();
    };
    if (state_ != ConnectionState::Connected || in_close_ || !channel_ || !send_buf_)
        return;
    if (send_buf_->readablebytes() == 0) {
        send_hold_move_ = false;
        ParkProbe::EndEpisode(connid_);
        send_move_hold_off_ = 0;
        send_move_sticky_ = false;
        send_hold_since_ms_ = 0;
        send_partial_prefix_ = 0;
        partial_is_control_ = false;
        control_run_ = 0;
        control_hold_end_ = 0;
        if (channel_->IsWriting())
            channel_->DisableWrite();
        notify_drain();
        if (SendBufV2Enabled() && send_v2_.pending())
            FlushSendBufV2(UnsentBytes() <= kLatestMoveKernelBudget);
        return;
    }
    // 只剩压住的最新移动帧时关掉写兴趣。水平触发下一直可写会空转。
    if (send_hold_move_ && send_move_hold_off_ == 0 && UnsentBytes() > kLatestMoveKernelBudget &&
        channel_->IsWriting())
        channel_->DisableWrite();
    if (send_hold_move_)
        ArmParkedMoveRetry();
    notify_drain();
}

void TcpConnection::ArmParkedMoveRetry() {
    if (move_retry_armed_ || !loop_ || !send_hold_move_)
        return;
    if (state_ != ConnectionState::Connected || in_close_)
        return;
    move_retry_armed_ = true;
    std::weak_ptr<TcpConnection> weak = shared_from_this();
    loop_->RunAfter(0.2, [weak]() {
        auto live = weak.lock();
        if (!live)
            return;
        live->OnParkedMoveTimer();
    });
}

void TcpConnection::OnParkedMoveTimer() {
    move_retry_armed_ = false;
    ResumeParkedMove();
}

void TcpConnection::ResumeParkedMove() {
    if (state_ != ConnectionState::Connected || in_close_ || !send_buf_ || !send_hold_move_)
        return;
    NoteParkSample();
    const int unsent = UnsentBytes();
    const int64_t age = send_hold_since_ms_ > 0 ? HoldNowMs() - send_hold_since_ms_ : 0;
    const ParkedMoveDecision decision = DecideParkedMove(false, unsent, age);
    if (decision == ParkedMoveDecision::SkipUnsent) {
        NoteAoiSkipUnsent();
        ArmParkedMoveRetry();
        return;
    }
    NoteAoiWriteRoom();
    if (SendBufV2Enabled() && send_v2_.has_move() && !send_move_sticky_) {
        FlushSendBufV2(true);
        return;
    }
    send_hold_move_ = false;
    WriteNonBlocking();
    if (state_ == ConnectionState::Connected && !in_close_ && send_buf_ &&
        send_buf_->readablebytes() > 0) {
        const bool move_entered = move_commit_pending_ && move_commit_bytes_ > 0 &&
                                  move_commit_left_ < move_commit_bytes_;
        if (move_entered) {
            // 这帧已经有字节进了内核，剩下的半帧等 EPOLLOUT，不能删。
            send_hold_since_ms_ = 0;
            send_move_sticky_ = true;
        } else {
            // write 返回 EAGAIN。帧还整段在应用缓冲里，继续停放，等队列低于 16KB 再写。
            send_hold_move_ = true;
            if (send_hold_since_ms_ == 0)
                send_hold_since_ms_ = HoldNowMs();
            send_move_sticky_ = false;
        }
    } else {
        send_hold_since_ms_ = 0;
        send_move_sticky_ = false;
    }
    ArmWriteIfNeeded();
}

void TcpConnection::ArmWriteIfNeeded() {
    if (!channel_ || state_ != ConnectionState::Connected || in_close_ || !send_buf_)
        return;
    if (send_buf_->readablebytes() == 0) {
        if (channel_->IsWriting())
            channel_->DisableWrite();
        return;
    }
    if (send_hold_move_ && send_move_hold_off_ == 0 && UnsentBytes() > kLatestMoveKernelBudget) {
        if (channel_->IsWriting())
            channel_->DisableWrite();
        return;
    }
    channel_->EnableWrite();
}

TimeStamp TcpConnection::timestamp() const { return timestamp_; }
void TcpConnection::UpdateTimeStamp(TimeStamp now) { timestamp_ = now; }

void TcpConnection::DropFileSend() {
    if (file_send_fd_ >= 0) {
        ::close(file_send_fd_);
        file_send_fd_ = -1;
    }
    file_send_offset_ = 0;
    file_send_size_ = 0;
}

void TcpConnection::ContinueFileSend() {
    if (file_send_fd_ < 0 || state_ != ConnectionState::Connected || in_close_)
        return;
    // 先写完已经排队的字节。这一轮写不动就等 EPOLLOUT，不再占住当前线程。
    while (send_buf_ && send_buf_->readablebytes() > 0 && state_ == ConnectionState::Connected &&
           !in_close_) {
        const int before = send_buf_->readablebytes();
        WriteNonBlocking();
        if (state_ != ConnectionState::Connected || in_close_)
            return;
        if (!send_buf_ || send_buf_->readablebytes() < before)
            continue;
        if (channel_)
            channel_->EnableWrite();
        return;
    }
    if (state_ != ConnectionState::Connected || in_close_)
        return;

    // 内核通过 offset 指针推进读位置。不要把返回值再加到 offset 上。
    while (file_send_offset_ < file_send_size_) {
        const ssize_t n = ::sendfile(connfd_, file_send_fd_, &file_send_offset_,
                                     static_cast<size_t>(file_send_size_ - file_send_offset_));
        if (n > 0)
            continue;
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (channel_)
                channel_->EnableWrite();
            return;
        }
        DropFileSend();
        return;
    }
    DropFileSend();
    if (channel_ && (!send_buf_ || send_buf_->readablebytes() == 0) && channel_->IsWriting())
        channel_->DisableWrite();
}

void TcpConnection::SendFile(int filefd, int size) {
    FlushSmallPush();
    if (filefd < 0 || size < 0 || state_ != ConnectionState::Connected || in_close_)
        return;
    DropFileSend();
    // 调用方在返回后会关掉自己的 fd。这里保留一份副本，等可写再发。
    const int owned = ::dup(filefd);
    if (owned < 0) {
        LOG_ERROR << "TcpConnection::SendFile dup failed id#" << connid_;
        return;
    }
    file_send_fd_ = owned;
    file_send_offset_ = 0;
    file_send_size_ = static_cast<off_t>(size);
    ContinueFileSend();
}
