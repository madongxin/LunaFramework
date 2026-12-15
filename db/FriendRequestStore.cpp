/**
 * @file FriendRequestStore.cpp
 * @brief 申请、接受和拒绝共用申请状态，事务由各操作独立完成。
 */

#include "FriendStoreInternal.h"

#include "Connection.h"
#include "ConnectionPool.h"
#include "FriendEnvConfig.h"
#include "Logging.h"
#include <mysql/mysql.h>

#include <chrono>
#include <cstring>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

using namespace friend_store_internal;

void FriendStore::Apply(const gdb::FriendOpReq &req, gdb::FriendOpRsp *rsp) {
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn) {
        Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "mysql unavailable");
        return;
    }
    const std::string name_fp = req.exact_name();
    if (name_fp.size() > 64) {
        Fail(rsp, "ERR_INVALID_ARGUMENT", "exact_name too long");
        return;
    }
    if (!conn->begin()) {
        Fail(rsp, "ERR_INTERNAL", "begin failed");
        return;
    }
    auto rollback = [&]() { conn->rollback(); };
    gdb::FriendBriefDb target;
    uint64_t b = req.target_player_id();
    if (b == 0 && !name_fp.empty()) {
        bool amb = false;
        if (!LoadProfileByName(conn.get(), name_fp, &target, &amb)) {
            if (TakeIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "APPLY",
                                0, 0, rsp, name_fp)) {
                rollback();
                return;
            }
            rollback();
            Fail(rsp, amb ? "ERR_NAME_AMBIGUOUS" : "ERR_PLAYER_NOT_FOUND",
                 amb ? "ambiguous" : "not found");
            PersistIdem(conn.get(), req.actor_player_id(), req.idempotency_key(), "APPLY", rsp,
                        name_fp);
            return;
        }
        b = target.player_id();
    } else if (!LoadProfile(conn.get(), b, &target)) {
        if (TakeIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "APPLY", b, 0,
                            rsp, name_fp)) {
            rollback();
            return;
        }
        RollbackAndFail(conn.get(), rsp, "ERR_PLAYER_NOT_FOUND", "not found");
        if (b != 0)
            rsp->set_peer_player_id(b);
        PersistIdem(conn.get(), req.actor_player_id(), req.idempotency_key(), "APPLY", rsp,
                    name_fp);
        return;
    }
    if (b != 0 && !name_fp.empty()) {
        gdb::FriendBriefDb named;
        bool amb = false;
        if (!LoadProfileByName(conn.get(), name_fp, &named, &amb) || named.player_id() != b) {
            if (TakeIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "APPLY",
                                0, 0, rsp, name_fp)) {
                rollback();
                return;
            }
            rollback();
            Fail(rsp, amb ? "ERR_NAME_AMBIGUOUS" : "ERR_INVALID_ARGUMENT",
                 amb ? "ambiguous" : "id and name disagree");
            PersistIdem(conn.get(), req.actor_player_id(), req.idempotency_key(), "APPLY", rsp,
                        name_fp);
            return;
        }
    }
    if (TakeIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "APPLY", b, 0,
                        rsp, name_fp)) {
        rollback();
        return;
    }
    const uint64_t a = req.actor_player_id();
    rsp->set_peer_player_id(b);
    if (a == b) {
        RollbackAndFail(conn.get(), rsp, "ERR_CANNOT_ADD_SELF", "self");
        PersistIdem(conn.get(), a, req.idempotency_key(), "APPLY", rsp, name_fp);
        return;
    }
    const SqlBool self_block = Blocked(conn.get(), a, b);
    const SqlBool peer_block = Blocked(conn.get(), b, a);
    if (self_block == SqlBool::Error || peer_block == SqlBool::Error) {
        RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "lookup failed");
        return;
    }
    if (self_block == SqlBool::Yes) {
        RollbackAndFail(conn.get(), rsp, "ERR_ALREADY_BLOCKED", "blocked");
        PersistIdem(conn.get(), a, req.idempotency_key(), "APPLY", rsp, name_fp);
        return;
    }
    if (peer_block == SqlBool::Yes) {
        rollback();
        rsp->set_privacy_ok(true);
        rsp->set_peer_player_id(b);
        Ok(rsp);
        rsp->set_request_id(0);
        PersistIdem(conn.get(), a, req.idempotency_key(), "APPLY", rsp, name_fp);
        return;
    }
    const SqlBool already = IsFriend(conn.get(), a, b);
    if (already == SqlBool::Error) {
        RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "lookup failed");
        return;
    }
    if (already == SqlBool::Yes) {
        RollbackAndFail(conn.get(), rsp, "ERR_ALREADY_FRIEND", "already friend");
        PersistIdem(conn.get(), a, req.idempotency_key(), "APPLY", rsp, name_fp);
        return;
    }
    const int64_t now = NowUnix();
    const int64_t sent = PendingId(conn.get(), a, b, now, true);
    if (sent < 0) {
        RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "lookup failed");
        return;
    }
    if (sent > 0) {
        RollbackAndFail(conn.get(), rsp, "ERR_REQUEST_ALREADY_SENT", "already sent");
        rsp->set_request_id(static_cast<uint64_t>(sent));
        PersistIdem(conn.get(), a, req.idempotency_key(), "APPLY", rsp, name_fp);
        return;
    }
    const int64_t incoming = PendingId(conn.get(), b, a, now, true);
    if (incoming < 0) {
        RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "lookup failed");
        return;
    }
    if (incoming > 0) {
        RollbackAndFail(conn.get(), rsp, "ERR_INCOMING_REQUEST_EXISTS", "incoming exists");
        rsp->set_request_id(static_cast<uint64_t>(incoming));
        PersistIdem(conn.get(), a, req.idempotency_key(), "APPLY", rsp, name_fp);
        return;
    }
    const int64_t ac = CountSql(
        conn.get(), "SELECT COUNT(*) FROM friend_relation WHERE player_id=" + std::to_string(a));
    const int64_t bc = CountSql(
        conn.get(), "SELECT COUNT(*) FROM friend_relation WHERE player_id=" + std::to_string(b));
    if (ac < 0 || bc < 0) {
        RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "count failed");
        return;
    }
    if (ac >= FriendCap()) {
        RollbackAndFail(conn.get(), rsp, "ERR_FRIEND_LIMIT", "self cap");
        PersistIdem(conn.get(), a, req.idempotency_key(), "APPLY", rsp, name_fp);
        return;
    }
    if (bc >= FriendCap()) {
        RollbackAndFail(conn.get(), rsp, "ERR_TARGET_FRIEND_LIMIT", "target cap");
        PersistIdem(conn.get(), a, req.idempotency_key(), "APPLY", rsp, name_fp);
        return;
    }
    const int64_t inbox = CountSql(
        conn.get(), "SELECT COUNT(*) FROM friend_request WHERE to_player_id=" + std::to_string(b) +
                        " AND status=0 AND expire_at>=" + std::to_string(now));
    const int64_t outbox =
        CountSql(conn.get(),
                 "SELECT COUNT(*) FROM friend_request WHERE from_player_id=" + std::to_string(a) +
                     " AND status=0 AND expire_at>=" + std::to_string(now));
    if (inbox < 0 || outbox < 0) {
        RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "count failed");
        return;
    }
    if (inbox >= PendingCap() || outbox >= PendingCap()) {
        RollbackAndFail(conn.get(), rsp, "ERR_PENDING_LIMIT", "pending cap");
        PersistIdem(conn.get(), a, req.idempotency_key(), "APPLY", rsp, name_fp);
        return;
    }
    const int64_t expire = now + static_cast<int64_t>(ExpireDays()) * 86400;
    const std::string ikey =
        req.idempotency_key().empty()
            ? ("n:" + std::to_string(now) + ":" + std::to_string(a) + ":" + std::to_string(b))
            : conn->EscapeSql(req.idempotency_key());
    uint64_t rid = 0;
    bool inserted = false;
    for (int n = 0; n < 5 && !inserted; ++n) {
        rid = (static_cast<uint64_t>(now) << 20) ^ (a << 4) ^ b ^ (static_cast<uint64_t>(n) << 48);
        if (rid == 0)
            rid = a ^ (b << 1) ^ 1;
        const int64_t used =
            CountSql(conn.get(),
                     "SELECT COUNT(*) FROM friend_request WHERE request_id=" + std::to_string(rid));
        if (used < 0) {
            RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "count failed");
            return;
        }
        if (used > 0)
            continue;
        std::ostringstream ins;
        ins << "INSERT INTO friend_request(request_id,from_player_id,to_player_id,status,created_at,"
               "updated_at,expire_at,idempotency_key) VALUES("
            << rid << "," << a << "," << b << "," << kPending << "," << now << "," << now << ","
            << expire << ",'" << ikey << "')";
        inserted = conn->update(ins.str());
    }
    if (!inserted) {
        RollbackAndFail(conn.get(), rsp, "ERR_RELATION_CONFLICT", "insert conflict");
        return;
    }
    *rsp->mutable_player() = target;
    rsp->set_request_id(rid);
    rsp->set_peer_player_id(b);
    rsp->set_notify_kind("request");
    gdb::FriendBriefDb actor;
    if (!LoadProfile(conn.get(), a, &actor)) {
        actor.set_player_id(a);
    }
    auto *rq = rsp->add_requests();
    rq->set_request_id(rid);
    rq->set_created_at(static_cast<uint64_t>(now));
    rq->set_expire_at(static_cast<uint64_t>(expire));
    *rq->mutable_applicant() = actor;
    Ok(rsp);
    if (!SaveIdempotency(conn.get(), a, req.idempotency_key(), "APPLY", *rsp, name_fp)) {
        RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "idempotency save failed");
        return;
    }
    if (!conn->commit()) {
        RollbackAndFail(conn.get(), rsp, "ERR_INTERNAL", "commit failed");
    }
}

void FriendStore::Accept(const gdb::FriendOpReq &req, gdb::FriendOpRsp *rsp) {
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn) {
        Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "mysql unavailable");
        return;
    }
    if (TakeIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "ACCEPT", 0,
                        req.request_id(), rsp)) {
        if (rsp->ok() && rsp->peer_player_id() != 0)
            LoadProfile(conn.get(), rsp->peer_player_id(), rsp->mutable_player());
        return;
    }
    if (req.request_id() == 0) {
        Fail(rsp, "ERR_INVALID_ARGUMENT", "request_id required");
        return;
    }
    if (!conn->begin()) {
        Fail(rsp, "ERR_INTERNAL", "begin failed");
        return;
    }
    std::ostringstream sel;
    sel << "SELECT request_id,from_player_id,to_player_id,status,expire_at FROM friend_request "
           "WHERE request_id="
        << req.request_id() << " FOR UPDATE";
    MYSQL_RES *res = conn->query(sel.str());
    if (!res) {
        RollbackAndFail(conn.get(), rsp, "ERR_INTERNAL", "select failed");
        return;
    }
    MYSQL_ROW row = mysql_fetch_row(res);
    if (!row) {
        mysql_free_result(res);
        RollbackAndFail(conn.get(), rsp, "ERR_REQUEST_NOT_FOUND", "not found");
        rsp->set_request_id(req.request_id());
        PersistIdem(conn.get(), req.actor_player_id(), req.idempotency_key(), "ACCEPT", rsp);
        return;
    }
    const uint64_t from = ParseU64(row[1]);
    const uint64_t to = ParseU64(row[2]);
    const int status = row[3] ? std::atoi(row[3]) : 0;
    const int64_t expire = row[4] ? static_cast<int64_t>(ParseU64(row[4])) : 0;
    mysql_free_result(res);
    if (to != req.actor_player_id()) {
        RollbackAndFail(conn.get(), rsp, "ERR_REQUEST_NOT_FOUND", "not recipient");
        SaveIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "ACCEPT", *rsp);
        return;
    }
    const SqlBool already_friends = IsFriend(conn.get(), to, from);
    if (already_friends == SqlBool::Error) {
        RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "lookup failed");
        return;
    }
    if (status == kAccepted && already_friends == SqlBool::Yes) {
        gdb::FriendBriefDb brief;
        LoadProfile(conn.get(), from, &brief);
        *rsp->mutable_player() = brief;
        rsp->set_peer_player_id(from);
        rsp->set_request_id(req.request_id());
        Ok(rsp);
        rsp->set_idempotent_hit(true);
        SaveIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "ACCEPT", *rsp);
        conn->commit();
        return;
    }
    if (status != kPending) {
        RollbackAndFail(conn.get(), rsp, "ERR_REQUEST_NOT_FOUND", "not pending");
        SaveIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "ACCEPT", *rsp);
        return;
    }
    if (expire < NowUnix()) {
        const bool marked = ExecSql(conn.get(),
                                    "UPDATE friend_request SET status=" + std::to_string(kExpired) +
                                        ",updated_at=" + std::to_string(NowUnix()) +
                                        " WHERE request_id=" + std::to_string(req.request_id()),
                                    true);
        if (!marked || !conn->commit())
            conn->rollback();
        Fail(rsp, "ERR_REQUEST_EXPIRED", "expired");
        rsp->set_request_id(req.request_id());
        PersistIdem(conn.get(), req.actor_player_id(), req.idempotency_key(), "ACCEPT", rsp);
        return;
    }
    const SqlBool blocked_by_self = Blocked(conn.get(), to, from);
    const SqlBool blocked_by_peer = Blocked(conn.get(), from, to);
    if (blocked_by_self == SqlBool::Error || blocked_by_peer == SqlBool::Error) {
        RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "lookup failed");
        return;
    }
    if (blocked_by_self == SqlBool::Yes || blocked_by_peer == SqlBool::Yes) {
        RollbackAndFail(conn.get(), rsp, "ERR_RELATION_CONFLICT", "blocked");
        SaveIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "ACCEPT", *rsp);
        return;
    }
    const int64_t ac = CountSql(
        conn.get(), "SELECT COUNT(*) FROM friend_relation WHERE player_id=" + std::to_string(to));
    const int64_t bc = CountSql(
        conn.get(), "SELECT COUNT(*) FROM friend_relation WHERE player_id=" + std::to_string(from));
    if (ac < 0 || bc < 0) {
        RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "count failed");
        return;
    }
    if (ac >= FriendCap()) {
        RollbackAndFail(conn.get(), rsp, "ERR_FRIEND_LIMIT", "self cap");
        SaveIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "ACCEPT", *rsp);
        return;
    }
    if (bc >= FriendCap()) {
        RollbackAndFail(conn.get(), rsp, "ERR_TARGET_FRIEND_LIMIT", "target cap");
        SaveIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "ACCEPT", *rsp);
        return;
    }
    const int64_t now = NowUnix();
    std::ostringstream ins;
    ins << "INSERT INTO friend_relation(player_id,friend_player_id,remark,source,created_at,"
           "updated_at) VALUES("
        << to << "," << from << ",'',0," << now << "," << now << "),(" << from << "," << to
        << ",'',0," << now << "," << now << ")";
    if (!conn->update(ins.str())) {
        RollbackAndFail(conn.get(), rsp, "ERR_RELATION_CONFLICT", "insert friend failed");
        return;
    }
    if (!ExecSql(conn.get(),
                 "UPDATE friend_request SET status=" + std::to_string(kAccepted) + ",updated_at=" +
                     std::to_string(now) + " WHERE request_id=" + std::to_string(req.request_id()),
                 true) ||
        !ExecSql(conn.get(),
                 "UPDATE friend_request SET status=" + std::to_string(kCanceled) + ",updated_at=" +
                     std::to_string(now) + " WHERE status=" + std::to_string(kPending) +
                     " AND ((from_player_id=" + std::to_string(from) + " AND to_player_id=" +
                     std::to_string(to) + ") OR (from_player_id=" + std::to_string(to) +
                     " AND to_player_id=" + std::to_string(from) + ")) AND request_id<>" +
                     std::to_string(req.request_id()),
                 false)) {
        RollbackAndFail(conn.get(), rsp, "ERR_INTERNAL", "accept update failed");
        return;
    }
    gdb::FriendBriefDb brief;
    LoadProfile(conn.get(), from, &brief);
    *rsp->mutable_player() = brief;
    rsp->set_peer_player_id(from);
    rsp->set_request_id(req.request_id());
    rsp->set_notify_kind("added");
    gdb::FriendBriefDb accepter;
    if (!LoadProfile(conn.get(), to, &accepter)) {
        accepter.set_player_id(to);
    }
    *rsp->add_requests()->mutable_applicant() = accepter;
    Ok(rsp);
    if (!SaveIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "ACCEPT",
                         *rsp)) {
        RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "idempotency save failed");
        return;
    }
    if (!conn->commit()) {
        RollbackAndFail(conn.get(), rsp, "ERR_INTERNAL", "commit failed");
    }
}

void FriendStore::Reject(const gdb::FriendOpReq &req, gdb::FriendOpRsp *rsp) {
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn) {
        Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "mysql unavailable");
        return;
    }
    if (TakeIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "REJECT", 0,
                        req.request_id(), rsp))
        return;
    if (req.request_id() == 0) {
        Fail(rsp, "ERR_INVALID_ARGUMENT", "request_id required");
        return;
    }
    if (!conn->begin()) {
        Fail(rsp, "ERR_INTERNAL", "begin failed");
        return;
    }
    std::ostringstream sel;
    sel << "SELECT to_player_id,status FROM friend_request WHERE request_id=" << req.request_id()
        << " FOR UPDATE";
    MYSQL_RES *res = conn->query(sel.str());
    if (!res) {
        RollbackAndFail(conn.get(), rsp, "ERR_INTERNAL", "select failed");
        return;
    }
    MYSQL_ROW row = mysql_fetch_row(res);
    if (!row) {
        mysql_free_result(res);
        RollbackAndFail(conn.get(), rsp, "ERR_REQUEST_NOT_FOUND", "not found");
        SaveIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "REJECT", *rsp);
        return;
    }
    const uint64_t to = ParseU64(row[0]);
    const int status = row[1] ? std::atoi(row[1]) : 0;
    mysql_free_result(res);
    if (to != req.actor_player_id()) {
        RollbackAndFail(conn.get(), rsp, "ERR_REQUEST_NOT_FOUND", "not recipient");
        SaveIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "REJECT", *rsp);
        return;
    }
    if (status == kRejected) {
        Ok(rsp);
        rsp->set_idempotent_hit(true);
        rsp->set_request_id(req.request_id());
        SaveIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "REJECT", *rsp);
        conn->commit();
        return;
    }
    if (status != kPending) {
        RollbackAndFail(conn.get(), rsp, "ERR_REQUEST_NOT_FOUND", "not pending");
        SaveIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "REJECT", *rsp);
        return;
    }
    if (!ExecSql(conn.get(),
                 "UPDATE friend_request SET status=" + std::to_string(kRejected) +
                     ",updated_at=" + std::to_string(NowUnix()) +
                     " WHERE request_id=" + std::to_string(req.request_id()),
                 true)) {
        RollbackAndFail(conn.get(), rsp, "ERR_INTERNAL", "reject update failed");
        return;
    }
    rsp->set_request_id(req.request_id());
    Ok(rsp);
    if (!SaveIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "REJECT",
                         *rsp)) {
        RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "idempotency save failed");
        return;
    }
    if (!conn->commit()) {
        RollbackAndFail(conn.get(), rsp, "ERR_INTERNAL", "commit failed");
    }
}
