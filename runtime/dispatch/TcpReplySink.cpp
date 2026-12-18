/**
 * @file TcpReplySink.cpp
 * @brief TcpReplySink 实现：经 TcpConnection 回写外网帧
 */

#include "TcpReplySink.h"

#include "Buffer.h"
#include "ControlResponseOutbox.h"
#include "EventLoop.h"
#include "GatewayConnRegistry.h"
#include "Logging.h"
#include "OpsMetrics.h"
#include "AoiEvidence.h"
#include "ReplyTraffic.h"
#include "PacketTiming.h"
#include "ProtoFraming.h"
#include "ReplyStage.h"
#include "TcpConnection.h"
#include "AoiStrip.h"
#include "game.pb.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>

namespace {

std::atomic<AuthorityPoseObserverFn> g_authority_pose_observer{nullptr};

/** 从服务端权威响应提取观察者自身坐标更新（绝不从未经校验的请求提取）。 */
bool ExtractAuthorityPose(const game::GameResponse &gr, AoiViewerPoseUpdate *out) {
    if (!out)
        return false;
    if (gr.has_enter_map() && gr.enter_map().ok()) {
        const auto &em = gr.enter_map();
        if (em.has_self() && em.self().has_position()) {
            out->source = AoiViewerPoseSource::EnterMap;
            out->reset_seq = true;
            out->map_instance_id = em.map_instance_id();
            out->state_seq = em.self().state_seq();
            out->route_version = em.route_version();
            out->x = em.self().position().x();
            out->z = em.self().position().z();
            return true;
        }
        if (em.has_spawn_position()) {
            out->source = AoiViewerPoseSource::EnterMap;
            out->reset_seq = true;
            out->map_instance_id = em.map_instance_id();
            out->state_seq = 0;
            out->route_version = em.route_version();
            out->x = em.spawn_position().x();
            out->z = em.spawn_position().z();
            return true;
        }
        return false;
    }
    if (gr.has_move() && gr.move().has_position()) {
        // 接受与拒绝回包均携带服务端权威坐标，用于保持观察者位置准确
        const auto &mv = gr.move();
        out->source = AoiViewerPoseSource::Move;
        out->reset_seq = false;
        out->map_instance_id = 0;
        out->state_seq = mv.state_seq();
        out->route_version = 0;
        out->x = mv.position().x();
        out->z = mv.position().z();
        return true;
    }
    if (gr.has_full_snapshot() && gr.full_snapshot().ok() && gr.full_snapshot().has_self() &&
        gr.full_snapshot().self().has_position()) {
        const auto &fs = gr.full_snapshot();
        out->source = AoiViewerPoseSource::Snapshot;
        out->reset_seq = true;
        out->map_instance_id = fs.map_instance_id();
        out->state_seq = fs.self().state_seq();
        out->route_version = fs.route_version();
        out->x = fs.self().position().x();
        out->z = fs.self().position().z();
        return true;
    }
    if (gr.has_respawn() && gr.respawn().ok() && gr.respawn().has_self() &&
        gr.respawn().self().has_position()) {
        const auto &rs = gr.respawn();
        out->source = AoiViewerPoseSource::Respawn;
        out->reset_seq = false;
        out->map_instance_id = 0;
        out->state_seq = rs.self().state_seq();
        out->route_version = 0;
        out->x = rs.self().position().x();
        out->z = rs.self().position().z();
        return true;
    }
    if (gr.has_leave_map() && gr.leave_map().ok()) {
        out->source = AoiViewerPoseSource::LeaveMap;
        out->clear_only = true;
        return true;
    }
    if (gr.has_switch_line() && gr.switch_line().ok()) {
        const auto &sl = gr.switch_line();
        out->source = AoiViewerPoseSource::RouteSwitch;
        out->reset_seq = true;
        out->map_instance_id = sl.map_instance_id();
        out->route_version = sl.route_version();
        if (sl.has_self() && sl.self().has_position()) {
            out->state_seq = sl.self().state_seq();
            out->x = sl.self().position().x();
            out->z = sl.self().position().z();
            return true;
        }
        if (sl.has_spawn_position()) {
            out->state_seq = 0;
            out->x = sl.spawn_position().x();
            out->z = sl.spawn_position().z();
            return true;
        }
        return false;
    }
    if (gr.has_interact_portal() && gr.interact_portal().ok()) {
        const auto &ip = gr.interact_portal();
        out->source = AoiViewerPoseSource::RouteSwitch;
        out->reset_seq = true;
        out->map_instance_id = ip.map_instance_id();
        out->route_version = ip.route_version();
        if (ip.has_self() && ip.self().has_position()) {
            out->state_seq = ip.self().state_seq();
            out->x = ip.self().position().x();
            out->z = ip.self().position().z();
            return true;
        }
        if (ip.has_spawn_position()) {
            out->state_seq = 0;
            out->x = ip.spawn_position().x();
            out->z = ip.spawn_position().z();
            return true;
        }
        return false;
    }
    return false;
}

const char *KindOfResponse(const game::GameResponse &gr) {
    if (gr.has_server_hello())
        return "hello";
    if (gr.has_heartbeat())
        return "heartbeat";
    if (gr.has_reconnect())
        return "reconnect";
    if (gr.has_login())
        return "login";
    if (gr.has_register_())
        return "register";
    if (gr.has_enter_map())
        return "enter_map";
    if (gr.has_query_map_lines())
        return "query_lines";
    if (gr.has_move())
        return "move";
    if (gr.has_full_snapshot())
        return "snapshot";
    if (gr.has_friend_list())
        return "friend";
    if (gr.has_push_ack())
        return "push_ack";
    return "other";
}

int64_t SteadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool FrameHasFullSnapshot(const std::string &frame) {
    std::string buf = frame;
    std::string payload;
    if (gameproto::DecodeOneFrame(&buf, &payload) != gameproto::FrameDecodeResult::Complete)
        return false;
    game::GameResponse gr;
    return gr.ParseFromString(payload) && gr.has_full_snapshot();
}

}  // namespace

// 写缓冲里只含移动的 AOI 帧可以丢。全量快照的 aoi_entities 不能被截成空列表。
size_t DropQueuedAoiMoveFrames(TcpConnection *c, bool keep_newest) {
    if (!c)
        return 0;
    // 已经交给写路径，或还停在缓冲里等 1 秒写出的那一帧，都不能删。
    // 删掉后合并槽会反复挑中同一批人，其余机器人就停在原地。
    if (c->latest_move_awaiting_write() || c->holding_latest_move())
        return 0;
    std::string raw = c->CopySendBuf();
    if (raw.empty())
        return 0;
    const size_t prefix = std::min(c->send_partial_prefix(), raw.size());
    raw.erase(0, prefix);
    if (raw.empty())
        return 0;
    std::string keep;
    std::string newest_move;
    size_t dropped = 0;
    while (!raw.empty()) {
        std::string payload;
        const auto dr = gameproto::DecodeOneFrame(&raw, &payload);
        if (dr != gameproto::FrameDecodeResult::Complete) {
            keep.append(raw);
            break;
        }
        game::GameResponse gr;
        bool drop = false;
        if (gr.ParseFromString(payload) && gr.has_aoi_delta() && gr.aoi_delta().events_size() > 0) {
            drop = true;
            for (const auto &ev : gr.aoi_delta().events()) {
                if (ev.op() != 2) {
                    drop = false;
                    break;
                }
            }
        }
        std::string frame;
        if (!gameproto::EncodeFrame(payload, &frame)) {
            keep.append(raw);
            break;
        }
        if (drop) {
            if (keep_newest) {
                if (!newest_move.empty())
                    ++dropped;
                newest_move = std::move(frame);
            } else {
                ++dropped;
            }
            continue;
        }
        keep.append(frame);
    }
    if (!newest_move.empty())
        keep.append(newest_move);
    if (dropped != 0)
        c->ReplaceQueuedAfterPrefix(keep);
    return dropped;
}

size_t FilterQueuedAoiEntities(TcpConnection *c, const std::vector<uint64_t> &drop_ids) {
    if (!c || drop_ids.empty() || c->move_bytes_entered_kernel())
        return 0;
    const std::string raw = c->CopySendBuf();
    if (raw.empty())
        return 0;
    const size_t prefix = std::min(c->send_partial_prefix(), raw.size());
    const std::string tail = raw.substr(prefix);
    std::string keep;
    size_t removed = 0;
    bool changed = false;
    size_t off = 0;
    while (off < tail.size()) {
        std::string payload;
        size_t consumed = 0;
        const auto dr = gameproto::DecodeOneFrameFrom(tail, off, &payload, &consumed);
        if (dr != gameproto::FrameDecodeResult::Complete || consumed == 0) {
            keep.append(tail, off, std::string::npos);
            break;
        }
        const std::string frame = tail.substr(off, consumed);
        std::string rewritten;
        bool empty = false;
        int n = 0;
        if (RewriteAoiFrameDroppingEntities(frame, drop_ids, &rewritten, &empty, &n) && n > 0) {
            removed += static_cast<size_t>(n);
            changed = true;
            if (!empty)
                keep.append(rewritten);
        } else {
            keep.append(frame);
        }
        off += consumed;
    }
    if (changed)
        c->ReplaceQueuedAfterPrefix(keep);
    return removed;
}

void MakeRoomForControl(TcpConnection *c) {
    if (!c || !c->send_buf())
        return;
    // 心跳和重连回包不能排在移动帧后面。半帧前缀留给 ReplaceQueuedAfterPrefix，避免把已经写出的帧头截断。
    // 最新位置还在连接的合并槽里，这里丢掉的只是还没写进内核的旧移动帧。
    if (c->send_buf()->readablebytes() == 0)
        return;
    const int before = c->send_buf()->readablebytes();
    const size_t dropped = DropQueuedAoiMoveFrames(c, false);
    if (dropped == 0)
        return;
    static std::atomic<uint32_t> logs{0};
    if ((logs.fetch_add(1, std::memory_order_relaxed) & 255) == 0) {
        LOG_INFO << "control preempted move frames conn#" << c->id() << " moves=" << dropped
                 << " before=" << before << " remain=" << c->send_buf()->readablebytes();
    }
}

int SubmitControlOnLoop(const std::shared_ptr<TcpConnection> &conn, uint64_t seq, const char *kind,
                        const std::string &frame) {
    if (!conn || conn->state() != TcpConnection::Connected || frame.empty())
        return -1;
    std::weak_ptr<TcpConnection> weak = conn;
    ControlSendEnv env;
    env.try_send = [weak](const std::string &pending) -> int {
        auto live = weak.lock();
        if (!live || live->state() != TcpConnection::Connected)
            return -1;
        // 回包插到缓冲里的 MOVE 前面，不先把 MOVE 丢掉。只有这一帧写不进缓冲时才清 MOVE。
        // 1 和 2 都表示这一帧已经按序进入发送流，下一条可以继续写。
        auto rc = live->TrySendControl(pending, true);
        if (rc == TcpConnection::Blocked && DropQueuedAoiMoveFrames(live.get()) != 0 &&
            live->state() == TcpConnection::Connected)
            rc = live->TrySendControl(pending, true);
        return static_cast<int>(rc);
    };
    env.drop_moves = [weak]() -> size_t {
        auto live = weak.lock();
        if (!live)
            return 0;
        return DropQueuedAoiMoveFrames(live.get());
    };
    env.close_conn = [weak]() {
        auto live = weak.lock();
        if (!live || live->state() != TcpConnection::Connected)
            return;
        live->HandleClose();
    };
    env.arm_retry = [weak](std::function<void()> cb) {
        auto live = weak.lock();
        if (!live || !live->loop() || !cb)
            return;
        live->loop()->RunAfter(0.05, std::move(cb));
    };
    return ControlResponseOutbox::Instance().Submit(conn->id(), seq, kind ? kind : "other", frame,
                                                    std::move(env));
}

void SetAuthorityPoseObserver(AuthorityPoseObserverFn fn) {
    g_authority_pose_observer.store(fn, std::memory_order_release);
}

TcpReplySink::TcpReplySink(const std::shared_ptr<TcpConnection> &conn)
    : conn_(conn)
    , loop_(conn ? conn->loop() : nullptr) {}

void TcpReplySink::SendFrame(const std::string &response_frame) {
    uint64_t seq = 0;
    const char *kind = "other";
    auto business = reply_traffic::Other;
    AoiViewerPoseUpdate pose_update;
    bool has_pose_update = false;
    {
        std::string buf = response_frame;
        std::string payload;
        game::GameResponse gr;
        if (gameproto::DecodeOneFrame(&buf, &payload) == gameproto::FrameDecodeResult::Complete &&
            gr.ParseFromString(payload)) {
            kind = KindOfResponse(gr);
            business = reply_traffic::Classify(gr);
            seq = gr.seq();
            has_pose_update = ExtractAuthorityPose(gr, &pose_update);
        }
    }
    ReplyStage::Inc(kind, ReplyStage::GatewayCallbackReceived);
    ReplyStage::Inc(kind, ReplyStage::LogicResponseReady);
    if (!loop_) {
        ReplyStage::Inc(kind, ReplyStage::EventLoopEnqueueFailed);
        ReplyStage::Inc(kind, ReplyStage::ConnectionClosedBeforeReply);
        return;
    }
    ReplyStage::Inc(kind, ReplyStage::EventLoopEnqueued);
    auto weak = conn_;
    const int64_t enqueued_ms = SteadyMs();
    const bool snapshot = FrameHasFullSnapshot(response_frame);
    loop_->QueueOneFunc([weak, response_frame, enqueued_ms, seq, kind, snapshot, business,
                         has_pose_update, pose_update]() {
        auto c = weak.lock();
        if (!c || c->state() != TcpConnection::Connected) {
            ReplyStage::Inc(kind, ReplyStage::ConnectionClosedBeforeReply);
            LOG_WARN << "TcpReplySink conn gone bytes=" << response_frame.size() << " kind=" << kind
                     << " seq=" << seq;
            return;
        }
        if (has_pose_update) {
            if (auto obs = g_authority_pose_observer.load(std::memory_order_acquire))
                obs(c->id(), pose_update);
        }
        const int64_t wait_ms = SteadyMs() - enqueued_ms;
        uint64_t player = 0;
        GatewayConnRegistry::Bind bind;
        if (GatewayConnRegistry::Instance().FindByConnection(c->id(), &bind))
            player = bind.player_id;
        const int app = c->send_buf() ? c->send_buf()->readablebytes() : 0;
        const int unsent = c->unsent_bytes();
        NoteSendPending(app, unsent);
        AoiObserveBusySocket(c->id(), c->fd(), app, unsent);
        const bool piled = unsent > 16 * 1024;
        NotePktStage(kind, "reply_queue", wait_ms, c->id(), player, seq, app, unsent);
        if (std::strcmp(kind, "move") == 0) {
            AoiNoteMoveStage(AoiMoveStage::ReplyQueue, wait_ms * 1000, piled, true);
        }
        OpsMetrics::Instance().IncReplyGenerated();
        const auto send_t0 = std::chrono::steady_clock::now();
        const int rc = SubmitControlOnLoop(c, seq, kind, response_frame);
        if (std::strcmp(kind, "move") == 0) {
            const auto send_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now() - send_t0)
                                     .count();
            AoiNoteMoveStage(AoiMoveStage::ReplySend, send_us, piled, true);
        }
        if (rc < 0) {
            const bool heart = std::strcmp(kind, "heartbeat") == 0;
            AoiNoteFrameWrite(c->id(), response_frame, false,
                              rc < 0 ? AoiWriteFailReason::Closed : AoiWriteFailReason::QueueFull,
                              heart);
        } else if (std::strcmp(kind, "heartbeat") == 0) {
            AoiNoteTxBytes(AoiWriteFrame::Heartbeat, response_frame.size(), c->id());
        } else if (std::strcmp(kind, "move") == 0) {
            // MoveRsp 以前误记进 reply，导致 heartbeat 看起来恒为 0、reply 虚高。
            AoiNoteTxBytes(AoiWriteFrame::MoveReply, response_frame.size(), c->id());
        } else if (snapshot) {
            AoiNoteTxBytes(AoiWriteFrame::Snapshot, response_frame.size(), c->id());
        } else {
            reply_traffic::Note(business, response_frame.size(), true);
            AoiNoteTxBytes(AoiWriteFrame::Reply, response_frame.size(), c->id());
        }
        if (rc < 0 && snapshot) {
            LOG_WARN << "TcpReplySink full snapshot not queued conn#" << c->id()
                     << " bytes=" << response_frame.size();
        }
    });
}

void TcpReplySink::CloseConnection() {
    if (!loop_)
        return;
    auto weak = conn_;
    loop_->QueueOneFunc([weak]() {
        auto c = weak.lock();
        if (!c)
            return;
        if (c->state() != TcpConnection::Connected)
            return;
        c->HandleClose();
    });
}

std::shared_ptr<TcpConnection> TcpReplySink::tcp_connection() const { return conn_.lock(); }
