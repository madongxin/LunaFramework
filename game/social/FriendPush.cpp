/**
 * @brief 好友关系变更推送与在线状态扇出。按目标网关分批，保留队列生命周期。
 */

#include "FriendService.h"
#include "FriendServiceInternal.h"
#include "FriendEnvConfig.h"
#include "Logging.h"
#include "ServerStats.h"
#include "SessionStore.h"
#include "TimeNow.h"
#include "FriendPresenceBatch.h"
#include "GatewayPushClient.h"
#include "PushReplayStore.h"
#include "gateway_push.pb.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using friend_internal::LoadAllFriendIds;

namespace {
void NotePush(const std::string &message_type, bool ok) {
    auto bump = [&](std::atomic<uint64_t> &slot) { slot.fetch_add(1, std::memory_order_relaxed); };
    if (message_type == "friend.request.v1")
        bump(ok ? ServerStats::friend_push_ok_request : ServerStats::friend_push_fail_request);
    else if (message_type == "friend.added.v1")
        bump(ok ? ServerStats::friend_push_ok_added : ServerStats::friend_push_fail_added);
    else if (message_type == "friend.removed.v1")
        bump(ok ? ServerStats::friend_push_ok_removed : ServerStats::friend_push_fail_removed);
    else if (message_type == "friend.presence.v1")
        bump(ok ? ServerStats::friend_push_ok_presence : ServerStats::friend_push_fail_presence);
}

}  // namespace

void friend_internal::PushToPlayer(uint64_t player_id, const std::string &message_type, bool reliable,
                  const game::GameResponse &inner) {
    SessionRecord rec;
    if (!SessionStore::Instance().PeekSession(player_id, &rec) || rec.session_id.empty())
        return;
    const bool online = rec.state == SessionState::Online && !rec.gateway_id.empty();
    const bool hold_for_reconnect =
        reliable && (rec.state == SessionState::Online || rec.state == SessionState::Disconnected);
    std::string payload;
    if (!inner.SerializeToString(&payload))
        return;
    uint64_t seq = 0;
    if (hold_for_reconnect && PushReplayStore::Instance().Available()) {
        seq = PushReplayStore::Instance().AppendReliable(player_id, rec.session_id, message_type,
                                                         payload);
        if (seq == 0) {
            ServerStats::friend_replay_append_fail.fetch_add(1, std::memory_order_relaxed);
            LOG_WARN << "[friend] replay append failed type=" << message_type
                     << " player=" << player_id;
        }
    }
    if (!online)
        return;
    gwpush::PushBatchRequest preq;
    preq.set_gateway_instance_id(rec.gateway_id);
    auto *m = preq.add_messages();
    m->set_player_id(player_id);
    m->set_session_id(rec.session_id);
    m->set_server_seq(seq);
    m->set_message_type(message_type);
    m->set_payload(payload);
    m->set_reliable(reliable && seq != 0);
    m->set_coalescable(!(reliable && seq != 0));
    m->set_fence_token(rec.token);
    m->set_generation(rec.generation);
    gwpush::PushBatchResponse prsp;
    const bool pushed =
        GatewayPushClient::Instance().PushBatch(rec.gateway_id, preq, &prsp) && prsp.ok();
    NotePush(message_type, pushed);
    if (!pushed) {
        LOG_WARN << "[friend] PushBatch failed type=" << message_type << " player=" << player_id
                 << " msg=" << prsp.message();
    }
}

namespace {

int64_t SteadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 消息只发往当前批次所属的 Gateway，目标的会话与代次来自同一次在线查询。
void SendPresenceBatches(const std::vector<SessionStore::OnlinePushTarget> &targets,
                         const std::string &payload) {
    std::vector<FriendPresenceDest> dests;
    dests.reserve(targets.size());
    std::unordered_map<uint64_t, SessionStore::OnlinePushTarget> by_id;
    for (const auto &target : targets) {
        FriendPresenceDest dest;
        dest.player_id = target.player_id;
        dest.gateway_id = target.gateway_id;
        dests.push_back(dest);
        by_id[target.player_id] = target;
    }
    const size_t batch_max = static_cast<size_t>(FriendPresenceBatchMax());
    const auto batches = SplitPresenceBatches(dests, batch_max);
    for (const auto &batch : batches) {
        ServerStats::friend_presence_batch_size.store(batch.player_ids.size(),
                                                      std::memory_order_relaxed);
        gwpush::PushBatchRequest preq;
        preq.set_gateway_instance_id(batch.gateway_id);
        for (uint64_t id : batch.player_ids) {
            const auto it = by_id.find(id);
            if (it == by_id.end())
                continue;
            auto *m = preq.add_messages();
            m->set_player_id(id);
            m->set_session_id(it->second.session_id);
            m->set_server_seq(0);
            m->set_message_type("friend.presence.v1");
            m->set_payload(payload);
            m->set_reliable(false);
            m->set_coalescable(true);
            m->set_fence_token(it->second.fence_token);
            m->set_generation(it->second.generation);
        }
        if (preq.messages_size() == 0)
            continue;
        gwpush::PushBatchResponse prsp;
        const bool pushed =
            GatewayPushClient::Instance().PushBatch(batch.gateway_id, preq, &prsp) && prsp.ok();
        NotePush("friend.presence.v1", pushed);
        if (!pushed) {
            LOG_WARN << "[friend] presence batch failed gateway=" << batch.gateway_id
                     << " n=" << preq.messages_size();
        }
    }
}

void RunPresenceFanout(uint64_t player_id, bool online) {
    if (player_id == 0)
        return;
    const uint64_t now = static_cast<uint64_t>(WallNowMs() / 1000);
    SessionStore::Instance().RememberLastSeen(player_id, static_cast<int64_t>(now));
    std::vector<uint64_t> ids;
    if (SessionStore::Instance().ListFriendIdsFromCache(player_id, &ids)) {
        ServerStats::friend_cache_hit.fetch_add(1, std::memory_order_relaxed);
    } else {
        ServerStats::friend_cache_miss.fetch_add(1, std::memory_order_relaxed);
        if (!LoadAllFriendIds(player_id, &ids))
            return;
        if (!SessionStore::Instance().ReplaceFriendIdCache(player_id, ids))
            return;
    }
    if (ids.empty())
        return;
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<SessionStore::OnlinePushTarget> targets;
    const bool listed = SessionStore::Instance().BatchOnlinePushTargets(ids, &targets);
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    ServerStats::friend_online_batch_latency_ms_sum.fetch_add(static_cast<uint64_t>(ms),
                                                              std::memory_order_relaxed);
    ServerStats::friend_online_batch_latency_count.fetch_add(1, std::memory_order_relaxed);
    if (!listed)
        return;
    game::GameResponse inner;
    inner.set_ok(true);
    auto *p = inner.mutable_friend_presence_push();
    p->set_friend_player_id(player_id);
    p->set_online(online);
    p->set_last_online_time(now);
    std::string payload;
    if (!inner.SerializeToString(&payload))
        return;
    SendPresenceBatches(targets, payload);
}

struct PresenceFanoutQueue {
    std::mutex mu;
    std::condition_variable cv;
    struct Item {
        bool online = false;
        int64_t deadline_ms = 0;
    };
    std::unordered_map<uint64_t, Item> pending;
    size_t cap = 4096;
    int window_ms = 400;
    bool started = false;
    bool stop = false;
    std::thread worker;
};

PresenceFanoutQueue &PresenceQueue() {
    static PresenceFanoutQueue q;
    return q;
}

void PresenceFanoutLoop() {
    auto &q = PresenceQueue();
    for (;;) {
        std::vector<std::pair<uint64_t, bool>> due;
        {
            std::unique_lock<std::mutex> lk(q.mu);
            for (;;) {
                if (q.stop)
                    return;
                if (q.pending.empty()) {
                    q.cv.wait(lk, [&] { return q.stop || !q.pending.empty(); });
                    continue;
                }
                int64_t next = 0;
                for (const auto &kv : q.pending) {
                    if (next == 0 || kv.second.deadline_ms < next)
                        next = kv.second.deadline_ms;
                }
                const int64_t now = SteadyMs();
                if (now < next) {
                    q.cv.wait_for(lk, std::chrono::milliseconds(next - now));
                    continue;
                }
                for (auto it = q.pending.begin(); it != q.pending.end();) {
                    if (it->second.deadline_ms <= SteadyMs()) {
                        due.emplace_back(it->first, it->second.online);
                        it = q.pending.erase(it);
                    } else {
                        ++it;
                    }
                }
                break;
            }
        }
        for (const auto &item : due)
            RunPresenceFanout(item.first, item.second);
    }
}

void EnsurePresenceFanoutThread() {
    auto &q = PresenceQueue();
    std::lock_guard<std::mutex> lk(q.mu);
    if (q.started || q.stop)
        return;
    q.cap = static_cast<size_t>(FriendPresenceQueueMax());
    q.window_ms = FriendPresenceWindowMs();
    q.started = true;
    q.worker = std::thread(PresenceFanoutLoop);
}

void StopPresenceWorker() {
    auto &q = PresenceQueue();
    {
        std::lock_guard<std::mutex> lk(q.mu);
        q.stop = true;
    }
    q.cv.notify_all();
    if (q.worker.joinable())
        q.worker.join();
}
}  // namespace

void FriendService::StopPresenceFanout() { StopPresenceWorker(); }

/** 查在线好友 gateway，分批 Push presence；停服后 no-op。 */
void FriendService::FanoutPresence(uint64_t player_id, bool online) {
    if (player_id == 0)
        return;
    EnsurePresenceFanoutThread();
    auto &q = PresenceQueue();
    {
        std::lock_guard<std::mutex> lk(q.mu);
        if (q.stop)
            return;
        auto it = q.pending.find(player_id);
        if (it != q.pending.end()) {
            it->second.online = online;
            ServerStats::friend_presence_coalesced.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (q.pending.size() >= q.cap) {
            ServerStats::friend_presence_queue_drop.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        PresenceFanoutQueue::Item item;
        item.online = online;
        item.deadline_ms = SteadyMs() + q.window_ms;
        q.pending.emplace(player_id, item);
    }
    q.cv.notify_one();
}
