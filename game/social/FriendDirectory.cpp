/**
 * @brief 好友数据访问、分页查询与私聊黑名单校验。
 */

#include "FriendService.h"
#include "FriendServiceInternal.h"
#include "FriendEnvConfig.h"
#include "Logging.h"
#include "ServerStats.h"
#include "SessionStore.h"
#include "TimeNow.h"
#include "BrpcGameDbRepository.h"
#include "gamedb.pb.h"

#include <atomic>
#include <chrono>
#include <string>
#include <unordered_set>
#include <vector>

namespace friend_internal {

static int FriendPageLimit() {
    int v = FriendMaxCountFromEnv();
    if (v > 500)
        v = 500;
    return v;
}

bool CallFriendOp(const gdb::FriendOpReq &req, gdb::FriendOpRsp *rsp, std::string *err) {
    const auto t0 = std::chrono::steady_clock::now();
    bool ok = false;
    if (BrpcGameDbRepository::Instance().started())
        ok = BrpcGameDbRepository::Instance().FriendOp(req, rsp, err);
    else {
        if (err)
            *err = "gamedb unavailable";
        if (rsp) {
            rsp->set_ok(false);
            rsp->set_error_code("ERR_DEPENDENCY_UNAVAILABLE");
            rsp->set_message("gamedb unavailable");
        }
    }
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    ServerStats::friend_gamedb_latency_ms_sum.fetch_add(static_cast<uint64_t>(ms),
                                                        std::memory_order_relaxed);
    ServerStats::friend_gamedb_latency_count.fetch_add(1, std::memory_order_relaxed);
    if (req.op() == "LIST") {
        ServerStats::friend_list_latency_ms_sum.fetch_add(static_cast<uint64_t>(ms),
                                                          std::memory_order_relaxed);
        ServerStats::friend_list_latency_count.fetch_add(1, std::memory_order_relaxed);
    }
    if (!ok || (rsp && !rsp->ok() && rsp->error_code() == "ERR_DEPENDENCY_UNAVAILABLE"))
        ServerStats::friend_gamedb_error.fetch_add(1, std::memory_order_relaxed);
    if (rsp && rsp->error_code() == "ERR_RELATION_CONFLICT")
        ServerStats::friend_transaction_conflict.fetch_add(1, std::memory_order_relaxed);
    return ok;
}

bool LoadAllFriendIds(uint64_t player_id, std::vector<uint64_t> *out) {
    if (!out || player_id == 0)
        return false;
    out->clear();
    std::string cursor;
    const int page = FriendPageLimit();
    for (int i = 0; i < 8; ++i) {
        gdb::FriendOpReq op;
        op.set_op("LIST");
        op.set_actor_player_id(player_id);
        op.set_page_size(page);
        if (!cursor.empty())
            op.set_cursor(cursor);
        gdb::FriendOpRsp orsp;
        std::string err;
        if (!CallFriendOp(op, &orsp, &err) || !orsp.ok())
            return false;
        if (!orsp.next_cursor().empty() && orsp.next_cursor() == cursor)
            return false;
        for (int n = 0; n < orsp.friends_size(); ++n) {
            const uint64_t id = orsp.friends(n).player_id();
            if (id != 0)
                out->push_back(id);
        }
        if (orsp.next_cursor().empty())
            return true;
        if (orsp.friends_size() == 0)
            return false;
        cursor = orsp.next_cursor();
    }
    return false;
}

}  // namespace friend_internal

using friend_internal::CallFriendOp;

namespace {
bool LoadBlockSet(uint64_t player_id, std::unordered_set<uint64_t> *out) {
    if (!out || player_id == 0)
        return false;
    out->clear();
    std::vector<uint64_t> cached;
    if (SessionStore::Instance().ListBlockedIdsFromCache(player_id, &cached)) {
        ServerStats::friend_block_gate_cache_hit.fetch_add(1, std::memory_order_relaxed);
        out->insert(cached.begin(), cached.end());
        return true;
    }
    ServerStats::friend_block_gate_cache_miss.fetch_add(1, std::memory_order_relaxed);
    std::vector<uint64_t> ids;
    std::string cursor;
    int page = 100;
    page = FriendBlockMaxCountFromEnv(page);
    bool complete = false;
    for (int i = 0; i < 8; ++i) {
        gdb::FriendOpReq op;
        op.set_op("BLOCK_LIST");
        op.set_actor_player_id(player_id);
        op.set_page_size(page);
        if (!cursor.empty())
            op.set_cursor(cursor);
        gdb::FriendOpRsp orsp;
        std::string err;
        if (!CallFriendOp(op, &orsp, &err) || !orsp.ok())
            return false;
        if (!orsp.next_cursor().empty() && orsp.next_cursor() == cursor)
            return false;
        for (int n = 0; n < orsp.friends_size(); ++n) {
            const uint64_t id = orsp.friends(n).player_id();
            if (id != 0)
                ids.push_back(id);
        }
        if (orsp.next_cursor().empty()) {
            complete = true;
            break;
        }
        if (orsp.friends_size() == 0)
            return false;
        cursor = orsp.next_cursor();
    }
    if (!complete)
        return false;
    out->insert(ids.begin(), ids.end());
    if (!SessionStore::Instance().ReplaceBlockCache(player_id, ids))
        SessionStore::Instance().InvalidateBlockCache(player_id);
    return true;
}
}  // namespace

FriendWhisperGate FriendService::GateWhisper(uint64_t actor_player_id, uint64_t target_player_id,
                                             std::string *error_code) {
    std::unordered_set<uint64_t> actor_blocked;
    std::unordered_set<uint64_t> target_blocked;
    if (!LoadBlockSet(actor_player_id, &actor_blocked) ||
        !LoadBlockSet(target_player_id, &target_blocked)) {
        ServerStats::friend_block_gate_degraded.fetch_add(1, std::memory_order_relaxed);
        LOG_WARN << "[friend] whisper gate unavailable actor=" << actor_player_id
                 << " target=" << target_player_id;
        if (error_code)
            *error_code = "ERR_DEPENDENCY_UNAVAILABLE";
        return FriendWhisperGate::Reject;
    }
    if (actor_blocked.count(target_player_id) != 0) {
        if (error_code)
            *error_code = "ERR_ALREADY_BLOCKED";
        return FriendWhisperGate::Reject;
    }
    if (target_blocked.count(actor_player_id) != 0)
        return FriendWhisperGate::Hide;
    return FriendWhisperGate::Deliver;
}
