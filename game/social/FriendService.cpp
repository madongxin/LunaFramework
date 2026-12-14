/**
 * @brief 好友命令、关系变更及缓存更新。查询与通知通过模块内部接口调用。
 */

#include "FriendService.h"
#include "FriendServiceInternal.h"
#include "FriendEnvConfig.h"
#include "Logging.h"
#include "ServerStats.h"
#include "SessionStore.h"
#include "TimeNow.h"
#include "gamedb.pb.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using friend_internal::CallFriendOp;
using friend_internal::PushToPlayer;

namespace {

void CopyBrief(const gdb::FriendBriefDb &in, game::FriendBrief *out) {
    if (!out)
        return;
    out->set_player_id(in.player_id());
    out->set_name(in.name());
    out->set_level(in.level());
    out->set_profession(in.profession());
    out->set_avatar(in.avatar());
    out->set_last_online_time(in.last_online_time());
    out->set_remark(in.remark());
}

void AttachOnline(std::vector<game::FriendBrief *> briefs) {
    std::vector<uint64_t> ids;
    ids.reserve(briefs.size());
    for (auto *b : briefs) {
        if (b)
            ids.push_back(b->player_id());
    }
    std::vector<SessionStore::PublicPresence> pres;
    if (!SessionStore::Instance().BatchQueryPublicPresence(ids, &pres) ||
        pres.size() != ids.size()) {
        return;
    }
    for (size_t i = 0; i < briefs.size(); ++i) {
        if (!briefs[i])
            continue;
        const auto &st = pres[i].state;
        const bool on = (st == "online" || st == "disconnected");
        briefs[i]->set_online(on);
        if (on) {
            const int64_t seen = pres[i].last_online_unix;
            briefs[i]->set_last_online_time(seen > 0 ? static_cast<uint64_t>(seen)
                                                     : static_cast<uint64_t>(WallNowMs() / 1000));
        }
    }
    std::vector<uint64_t> offline_ids;
    std::vector<game::FriendBrief *> offline_briefs;
    for (size_t i = 0; i < briefs.size(); ++i) {
        if (!briefs[i] || briefs[i]->online() || briefs[i]->player_id() == 0)
            continue;
        offline_ids.push_back(briefs[i]->player_id());
        offline_briefs.push_back(briefs[i]);
    }
    std::vector<int64_t> seen;
    if (!offline_ids.empty() && SessionStore::Instance().BatchLastSeen(offline_ids, &seen)) {
        for (size_t i = 0; i < offline_briefs.size() && i < seen.size(); ++i) {
            if (seen[i] > 0)
                offline_briefs[i]->set_last_online_time(static_cast<uint64_t>(seen[i]));
        }
    }
}

void LogFriend(const char *op, uint64_t actor, uint64_t target, uint64_t request_id,
               const std::string &code) {
    LOG_INFO << "[friend] op=" << op << " actor=" << actor << " target=" << target
             << " request_id=" << request_id << " error=" << code;
}

void FillFail(game::GameResponse *rsp, const char *code, const char *msg);

bool RejectOperationId(const std::string &operation_id, game::GameResponse *rsp) {
    if (!operation_id.empty() && operation_id.size() <= 96)
        return false;
    FillFail(rsp, "ERR_INVALID_ARGUMENT", "operation_id required");
    return true;
}

void FillFail(game::GameResponse *rsp, const char *code, const char *msg) {
    rsp->set_ok(false);
    rsp->set_error_code(code);
    rsp->set_message(msg);
}

}  // namespace

FriendService &FriendService::Instance() {
    static FriendService g;
    return g;
}

namespace {
struct FriendPresenceInstall {
    FriendPresenceInstall() {
        SessionStore::Instance().SetFriendPresenceFn(
            [](uint64_t pid, bool on) { FriendService::Instance().FanoutPresence(pid, on); });
    }
} g_friend_presence_install;
}  // namespace

bool FriendService::HandleList(const game::FriendListReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_friend_list();
    gdb::FriendOpReq op;
    op.set_op("LIST");
    op.set_actor_player_id(req.player_id());
    op.set_cursor(req.cursor());
    op.set_page_size(req.page_size());
    gdb::FriendOpRsp orsp;
    std::string err;
    if (!CallFriendOp(op, &orsp, &err) && orsp.error_code().empty()) {
        body->set_ok(false);
        body->set_error_code("ERR_DEPENDENCY_UNAVAILABLE");
        body->set_message(err);
        FillFail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", err.c_str());
        return false;
    }
    body->set_ok(orsp.ok());
    body->set_error_code(orsp.error_code());
    body->set_message(orsp.message());
    body->set_next_cursor(orsp.next_cursor());
    body->set_friend_n(orsp.friend_n());
    body->set_friend_cap(orsp.friend_cap());
    std::vector<game::FriendBrief *> ptrs;
    for (int i = 0; i < orsp.friends_size(); ++i) {
        auto *b = body->add_friends();
        CopyBrief(orsp.friends(i), b);
        ptrs.push_back(b);
    }
    AttachOnline(ptrs);
    if (orsp.ok() && req.cursor().empty() && orsp.next_cursor().empty()) {
        std::vector<uint64_t> ids;
        for (auto *p : ptrs)
            if (p && p->player_id() != 0)
                ids.push_back(p->player_id());
        SessionStore::Instance().ReplaceFriendIdCache(req.player_id(), ids);
    }
    rsp->set_ok(orsp.ok());
    rsp->set_error_code(orsp.error_code());
    rsp->set_message(orsp.message());
    return orsp.ok();
}

namespace {
// 角色表没有区服列。这里只比较双方都在线时的会话 server_id。
// 任一方离线、会话没有 server_id、或 Redis 不可用时保持放行，避免把离线玩家全部拒绝。
bool SameRealm(uint64_t actor, uint64_t target) {
    if (!SessionStore::Instance().Available() || actor == 0 || target == 0)
        return true;
    SessionRecord actor_rec;
    SessionRecord target_rec;
    if (!SessionStore::Instance().PeekSession(actor, &actor_rec) ||
        !SessionStore::Instance().PeekSession(target, &target_rec))
        return true;
    if (actor_rec.server_id == 0 || target_rec.server_id == 0)
        return true;
    return actor_rec.server_id == target_rec.server_id;
}
}  // namespace

bool FriendService::HandleSearch(const game::FriendSearchReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_friend_search();
    if (req.player_id() == 0 || (req.target_player_id() == 0 && req.exact_name().empty())) {
        body->set_ok(false);
        body->set_error_code("ERR_INVALID_ARGUMENT");
        FillFail(rsp, "ERR_INVALID_ARGUMENT", "target required");
        return false;
    }
    if (req.target_player_id() != 0 && !SameRealm(req.player_id(), req.target_player_id())) {
        LOG_WARN << "[friend] op=search actor=" << req.player_id()
                 << " target=" << req.target_player_id() << " cross-realm";
        body->set_ok(false);
        body->set_error_code("ERR_PLAYER_NOT_FOUND");
        FillFail(rsp, "ERR_PLAYER_NOT_FOUND", "player not found");
        return false;
    }
    gdb::FriendOpReq op;
    op.set_op("SEARCH");
    op.set_actor_player_id(req.player_id());
    op.set_target_player_id(req.target_player_id());
    op.set_exact_name(req.exact_name());
    gdb::FriendOpRsp orsp;
    std::string err;
    CallFriendOp(op, &orsp, &err);
    body->set_ok(orsp.ok());
    body->set_error_code(orsp.error_code());
    body->set_message(orsp.message());
    if (orsp.has_player()) {
        CopyBrief(orsp.player(), body->mutable_player());
        std::vector<game::FriendBrief *> ptrs{body->mutable_player()};
        AttachOnline(ptrs);
    }
    body->set_relation(static_cast<game::FriendRelationState>(orsp.relation()));
    rsp->set_ok(orsp.ok());
    rsp->set_error_code(orsp.error_code());
    rsp->set_message(orsp.message());
    return orsp.ok();
}

bool FriendService::HandleApply(const game::FriendApplyReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_friend_apply();
    if (RejectOperationId(req.operation_id(), rsp)) {
        body->set_ok(false);
        body->set_error_code("ERR_INVALID_ARGUMENT");
        return false;
    }
    if (req.player_id() == 0 || (req.target_player_id() == 0 && req.exact_name().empty())) {
        body->set_ok(false);
        body->set_error_code("ERR_INVALID_ARGUMENT");
        FillFail(rsp, "ERR_INVALID_ARGUMENT", "target required");
        return false;
    }
    if (req.target_player_id() != 0 && !SameRealm(req.player_id(), req.target_player_id())) {
        LOG_WARN << "[friend] op=apply actor=" << req.player_id()
                 << " target=" << req.target_player_id() << " cross-realm";
        body->set_ok(false);
        body->set_error_code("ERR_PLAYER_NOT_FOUND");
        FillFail(rsp, "ERR_PLAYER_NOT_FOUND", "player not found");
        return false;
    }
    if (!SessionStore::Instance().ConsumeFriendApplyQuota(req.player_id())) {
        body->set_ok(false);
        body->set_error_code("ERR_OPERATION_TOO_FREQUENT");
        body->set_message("rate limited");
        FillFail(rsp, "ERR_OPERATION_TOO_FREQUENT", "rate limited");
        rsp->set_retryable(true);
        ServerStats::friend_request_denied.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    gdb::FriendOpReq op;
    op.set_op("APPLY");
    op.set_actor_player_id(req.player_id());
    op.set_target_player_id(req.target_player_id());
    op.set_exact_name(req.exact_name());
    op.set_idempotency_key(req.operation_id());
    gdb::FriendOpRsp orsp;
    std::string err;
    CallFriendOp(op, &orsp, &err);
    body->set_ok(orsp.ok());
    body->set_error_code(orsp.error_code());
    body->set_message(orsp.message());
    body->set_request_id(orsp.request_id());
    rsp->set_ok(orsp.ok());
    rsp->set_error_code(orsp.error_code());
    rsp->set_message(orsp.message());
    if (orsp.ok() && orsp.notify_kind() == "request" && orsp.peer_player_id() != 0) {
        game::GameResponse inner;
        inner.set_ok(true);
        inner.set_seq(0);
        auto *p = inner.mutable_friend_request_push();
        if (orsp.requests_size() > 0) {
            const auto &rq = orsp.requests(0);
            p->set_request_id(rq.request_id() != 0 ? rq.request_id() : orsp.request_id());
            p->set_created_at(rq.created_at());
            p->set_expire_at(rq.expire_at());
            CopyBrief(rq.applicant(), p->mutable_applicant());
        } else {
            p->set_request_id(orsp.request_id());
            p->set_created_at(static_cast<uint64_t>(WallNowMs() / 1000));
        }
        if (p->applicant().player_id() == 0)
            p->mutable_applicant()->set_player_id(req.player_id());
        std::vector<game::FriendBrief *> ptrs{p->mutable_applicant()};
        AttachOnline(ptrs);
        PushToPlayer(orsp.peer_player_id(), "friend.request.v1", true, inner);
    }
    if (orsp.ok())
        ServerStats::friend_request_ok.fetch_add(1, std::memory_order_relaxed);
    else if (orsp.error_code() == "ERR_DEPENDENCY_UNAVAILABLE")
        ServerStats::friend_request_error.fetch_add(1, std::memory_order_relaxed);
    else
        ServerStats::friend_request_denied.fetch_add(1, std::memory_order_relaxed);
    LogFriend("apply", req.player_id(), req.target_player_id(), orsp.request_id(),
              orsp.error_code());
    return orsp.ok();
}

bool FriendService::HandleRequestList(const game::FriendRequestListReq &req,
                                      game::GameResponse *rsp) {
    auto *body = rsp->mutable_friend_request_list();
    gdb::FriendOpReq op;
    op.set_op("REQUEST_LIST");
    op.set_actor_player_id(req.player_id());
    op.set_cursor(req.cursor());
    op.set_page_size(req.page_size());
    gdb::FriendOpRsp orsp;
    std::string err;
    CallFriendOp(op, &orsp, &err);
    body->set_ok(orsp.ok());
    body->set_error_code(orsp.error_code());
    body->set_message(orsp.message());
    body->set_next_cursor(orsp.next_cursor());
    std::vector<game::FriendBrief *> ptrs;
    for (int i = 0; i < orsp.requests_size(); ++i) {
        auto *it = body->add_requests();
        it->set_request_id(orsp.requests(i).request_id());
        it->set_created_at(orsp.requests(i).created_at());
        it->set_expire_at(orsp.requests(i).expire_at());
        CopyBrief(orsp.requests(i).applicant(), it->mutable_applicant());
        ptrs.push_back(it->mutable_applicant());
    }
    AttachOnline(ptrs);
    rsp->set_ok(orsp.ok());
    rsp->set_error_code(orsp.error_code());
    rsp->set_message(orsp.message());
    return orsp.ok();
}

bool FriendService::HandleAccept(const game::FriendAcceptReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_friend_accept();
    if (RejectOperationId(req.operation_id(), rsp)) {
        body->set_ok(false);
        body->set_error_code("ERR_INVALID_ARGUMENT");
        return false;
    }
    gdb::FriendOpReq op;
    op.set_op("ACCEPT");
    op.set_actor_player_id(req.player_id());
    op.set_request_id(req.request_id());
    op.set_idempotency_key(req.operation_id());
    gdb::FriendOpRsp orsp;
    std::string err;
    CallFriendOp(op, &orsp, &err);
    body->set_ok(orsp.ok());
    body->set_error_code(orsp.error_code());
    body->set_message(orsp.message());
    if (orsp.has_player()) {
        CopyBrief(orsp.player(), body->mutable_peer());
        std::vector<game::FriendBrief *> ptrs{body->mutable_peer()};
        AttachOnline(ptrs);
    }
    if (orsp.ok() && orsp.notify_kind() == "added" && orsp.peer_player_id() != 0) {
        game::GameResponse inner;
        inner.set_ok(true);
        auto *p = inner.mutable_friend_added_push();
        if (orsp.requests_size() > 0 && orsp.requests(0).has_applicant())
            CopyBrief(orsp.requests(0).applicant(), p->mutable_peer());
        else
            p->mutable_peer()->set_player_id(req.player_id());
        if (p->peer().player_id() == 0)
            p->mutable_peer()->set_player_id(req.player_id());
        std::vector<game::FriendBrief *> ptrs{p->mutable_peer()};
        AttachOnline(ptrs);
        SessionStore::Instance().AddFriendIdCache(req.player_id(), orsp.peer_player_id());
        SessionStore::Instance().AddFriendIdCache(orsp.peer_player_id(), req.player_id());
        PushToPlayer(orsp.peer_player_id(), "friend.added.v1", true, inner);
    }
    rsp->set_ok(orsp.ok());
    rsp->set_error_code(orsp.error_code());
    rsp->set_message(orsp.message());
    if (orsp.ok())
        ServerStats::friend_accept_total.fetch_add(1, std::memory_order_relaxed);
    LogFriend("accept", req.player_id(), orsp.peer_player_id(), req.request_id(),
              orsp.error_code());
    return orsp.ok();
}

bool FriendService::HandleReject(const game::FriendRejectReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_friend_reject();
    if (RejectOperationId(req.operation_id(), rsp)) {
        body->set_ok(false);
        body->set_error_code("ERR_INVALID_ARGUMENT");
        return false;
    }
    gdb::FriendOpReq op;
    op.set_op("REJECT");
    op.set_actor_player_id(req.player_id());
    op.set_request_id(req.request_id());
    op.set_idempotency_key(req.operation_id());
    gdb::FriendOpRsp orsp;
    std::string err;
    CallFriendOp(op, &orsp, &err);
    body->set_ok(orsp.ok());
    body->set_error_code(orsp.error_code());
    body->set_message(orsp.message());
    rsp->set_ok(orsp.ok());
    rsp->set_error_code(orsp.error_code());
    rsp->set_message(orsp.message());
    LogFriend("reject", req.player_id(), 0, req.request_id(), orsp.error_code());
    return orsp.ok();
}

bool FriendService::HandleDelete(const game::FriendDeleteReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_friend_delete();
    if (RejectOperationId(req.operation_id(), rsp)) {
        body->set_ok(false);
        body->set_error_code("ERR_INVALID_ARGUMENT");
        return false;
    }
    gdb::FriendOpReq op;
    op.set_op("DELETE");
    op.set_actor_player_id(req.player_id());
    op.set_target_player_id(req.friend_player_id());
    op.set_idempotency_key(req.operation_id());
    gdb::FriendOpRsp orsp;
    std::string err;
    CallFriendOp(op, &orsp, &err);
    body->set_ok(orsp.ok());
    body->set_error_code(orsp.error_code());
    body->set_message(orsp.message());
    if (orsp.ok() && orsp.notify_kind() == "removed" && orsp.peer_player_id() != 0) {
        game::GameResponse inner;
        inner.set_ok(true);
        inner.mutable_friend_removed_push()->set_friend_player_id(req.player_id());
        PushToPlayer(orsp.peer_player_id(), "friend.removed.v1", true, inner);
        SessionStore::Instance().RemoveFriendIdCache(req.player_id(), orsp.peer_player_id());
        SessionStore::Instance().RemoveFriendIdCache(orsp.peer_player_id(), req.player_id());
    }
    rsp->set_ok(orsp.ok());
    rsp->set_error_code(orsp.error_code());
    rsp->set_message(orsp.message());
    if (orsp.ok())
        ServerStats::friend_delete_total.fetch_add(1, std::memory_order_relaxed);
    LogFriend("delete", req.player_id(), req.friend_player_id(), 0, orsp.error_code());
    return orsp.ok();
}

bool FriendService::HandleBlock(const game::FriendBlockReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_friend_block();
    if (RejectOperationId(req.operation_id(), rsp)) {
        body->set_ok(false);
        body->set_error_code("ERR_INVALID_ARGUMENT");
        return false;
    }
    gdb::FriendOpReq op;
    op.set_op("BLOCK");
    op.set_actor_player_id(req.player_id());
    op.set_target_player_id(req.target_player_id());
    op.set_idempotency_key(req.operation_id());
    gdb::FriendOpRsp orsp;
    std::string err;
    CallFriendOp(op, &orsp, &err);
    body->set_ok(orsp.ok());
    body->set_error_code(orsp.error_code());
    body->set_message(orsp.message());
    if (orsp.ok() && orsp.notify_kind() == "removed" && orsp.peer_player_id() != 0) {
        game::GameResponse inner;
        inner.set_ok(true);
        inner.mutable_friend_removed_push()->set_friend_player_id(req.player_id());
        PushToPlayer(orsp.peer_player_id(), "friend.removed.v1", true, inner);
        SessionStore::Instance().RemoveFriendIdCache(req.player_id(), orsp.peer_player_id());
        SessionStore::Instance().RemoveFriendIdCache(orsp.peer_player_id(), req.player_id());
    }
    if (orsp.ok()) {
        SessionStore::Instance().InvalidateBlockCache(req.player_id());
        SessionStore::Instance().InvalidateBlockCache(req.target_player_id());
    }
    rsp->set_ok(orsp.ok());
    rsp->set_error_code(orsp.error_code());
    rsp->set_message(orsp.message());
    if (orsp.ok())
        ServerStats::friend_block_total.fetch_add(1, std::memory_order_relaxed);
    LogFriend("block", req.player_id(), req.target_player_id(), 0, orsp.error_code());
    return orsp.ok();
}

bool FriendService::HandleUnblock(const game::FriendUnblockReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_friend_unblock();
    if (RejectOperationId(req.operation_id(), rsp)) {
        body->set_ok(false);
        body->set_error_code("ERR_INVALID_ARGUMENT");
        return false;
    }
    gdb::FriendOpReq op;
    op.set_op("UNBLOCK");
    op.set_actor_player_id(req.player_id());
    op.set_target_player_id(req.target_player_id());
    op.set_idempotency_key(req.operation_id());
    gdb::FriendOpRsp orsp;
    std::string err;
    CallFriendOp(op, &orsp, &err);
    body->set_ok(orsp.ok());
    body->set_error_code(orsp.error_code());
    body->set_message(orsp.message());
    rsp->set_ok(orsp.ok());
    rsp->set_error_code(orsp.error_code());
    rsp->set_message(orsp.message());
    if (orsp.ok()) {
        SessionStore::Instance().InvalidateBlockCache(req.player_id());
        SessionStore::Instance().InvalidateBlockCache(req.target_player_id());
    }
    LogFriend("unblock", req.player_id(), req.target_player_id(), 0, orsp.error_code());
    return orsp.ok();
}

bool FriendService::HandleBlockList(const game::FriendBlockListReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_friend_block_list();
    gdb::FriendOpReq op;
    op.set_op("BLOCK_LIST");
    op.set_actor_player_id(req.player_id());
    op.set_cursor(req.cursor());
    op.set_page_size(req.page_size());
    gdb::FriendOpRsp orsp;
    std::string err;
    CallFriendOp(op, &orsp, &err);
    body->set_ok(orsp.ok());
    body->set_error_code(orsp.error_code());
    body->set_message(orsp.message());
    body->set_next_cursor(orsp.next_cursor());
    for (int i = 0; i < orsp.friends_size(); ++i)
        CopyBrief(orsp.friends(i), body->add_blocked());
    rsp->set_ok(orsp.ok());
    rsp->set_error_code(orsp.error_code());
    rsp->set_message(orsp.message());
    return orsp.ok();
}
