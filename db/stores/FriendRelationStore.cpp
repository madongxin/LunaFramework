/**
 * @file FriendRelationStore.cpp
 * @brief 好友删除、屏蔽检查及黑名单写入。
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

void FriendStore::DeleteFriend(const gdb::FriendOpReq &req, gdb::FriendOpRsp *rsp) {
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn) {
        Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "mysql unavailable");
        return;
    }
    if (TakeIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "DELETE",
                        req.target_player_id(), 0, rsp))
        return;
    const uint64_t a = req.actor_player_id();
    const uint64_t b = req.target_player_id();
    if (b == 0 || a == b) {
        Fail(rsp, "ERR_INVALID_ARGUMENT", "target required");
        return;
    }
    if (!conn->begin()) {
        Fail(rsp, "ERR_INTERNAL", "begin failed");
        return;
    }
    const SqlBool was = IsFriend(conn.get(), a, b);
    if (was == SqlBool::Error) {
        RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "lookup failed");
        return;
    }
    if (was == SqlBool::No) {
        RollbackAndFail(conn.get(), rsp, "ERR_NOT_FRIEND", "not friend");
        rsp->set_peer_player_id(b);
        PersistIdem(conn.get(), a, req.idempotency_key(), "DELETE", rsp);
        return;
    }
    if (!ExecSql(conn.get(),
                 "DELETE FROM friend_relation WHERE (player_id=" + std::to_string(a) +
                     " AND friend_player_id=" + std::to_string(b) + ") OR (player_id=" +
                     std::to_string(b) + " AND friend_player_id=" + std::to_string(a) + ")",
                 true)) {
        RollbackAndFail(conn.get(), rsp, "ERR_INTERNAL", "delete failed");
        return;
    }
    rsp->set_peer_player_id(b);
    rsp->set_notify_kind("removed");
    Ok(rsp);
    if (!SaveIdempotency(conn.get(), a, req.idempotency_key(), "DELETE", *rsp)) {
        RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "idempotency save failed");
        return;
    }
    if (!conn->commit()) {
        RollbackAndFail(conn.get(), rsp, "ERR_INTERNAL", "commit failed");
    }
}

void FriendStore::BlockGate(const gdb::FriendOpReq &req, gdb::FriendOpRsp *rsp) {
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn) {
        Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "mysql unavailable");
        return;
    }
    const uint64_t a = req.actor_player_id();
    const uint64_t b = req.target_player_id();
    if (b == 0 || a == b) {
        Fail(rsp, a == b ? "ERR_CANNOT_ADD_SELF" : "ERR_INVALID_ARGUMENT", "target");
        return;
    }
    const SqlBool self_block = Blocked(conn.get(), a, b);
    const SqlBool peer_block = Blocked(conn.get(), b, a);
    if (self_block == SqlBool::Error || peer_block == SqlBool::Error) {
        Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "lookup failed");
        return;
    }
    if (self_block == SqlBool::Yes) {
        Fail(rsp, "ERR_ALREADY_BLOCKED", "blocked");
        return;
    }
    if (peer_block == SqlBool::Yes) {
        rsp->set_privacy_ok(true);
        Ok(rsp);
        return;
    }
    Ok(rsp);
}

void FriendStore::Block(const gdb::FriendOpReq &req, gdb::FriendOpRsp *rsp) {
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn) {
        Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "mysql unavailable");
        return;
    }
    if (TakeIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "BLOCK",
                        req.target_player_id(), 0, rsp))
        return;
    const uint64_t a = req.actor_player_id();
    const uint64_t b = req.target_player_id();
    if (b == 0 || a == b) {
        Fail(rsp, a == b ? "ERR_CANNOT_ADD_SELF" : "ERR_INVALID_ARGUMENT", "target");
        return;
    }
    gdb::FriendBriefDb t;
    if (!LoadProfile(conn.get(), b, &t)) {
        Fail(rsp, "ERR_PLAYER_NOT_FOUND", "not found");
        rsp->set_peer_player_id(b);
        PersistIdem(conn.get(), a, req.idempotency_key(), "BLOCK", rsp);
        return;
    }
    if (!conn->begin()) {
        Fail(rsp, "ERR_INTERNAL", "begin failed");
        return;
    }
    const int64_t n = CountSql(conn.get(), "SELECT COUNT(*) FROM friend_block WHERE player_id=" +
                                               std::to_string(a));
    const SqlBool already = Blocked(conn.get(), a, b);
    const SqlBool was_friend = IsFriend(conn.get(), a, b);
    if (n < 0 || already == SqlBool::Error || was_friend == SqlBool::Error) {
        RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "lookup failed");
        return;
    }
    if (already == SqlBool::No && n >= BlockCap()) {
        RollbackAndFail(conn.get(), rsp, "ERR_PENDING_LIMIT", "block cap");
        rsp->set_peer_player_id(b);
        PersistIdem(conn.get(), a, req.idempotency_key(), "BLOCK", rsp);
        return;
    }
    const int64_t now = NowUnix();
    if (!ExecSql(conn.get(),
                 "INSERT IGNORE INTO friend_block(player_id,blocked_player_id,created_at) VALUES(" +
                     std::to_string(a) + "," + std::to_string(b) + "," + std::to_string(now) + ")",
                 false) ||
        !ExecSql(conn.get(),
                 "DELETE FROM friend_relation WHERE (player_id=" + std::to_string(a) +
                     " AND friend_player_id=" + std::to_string(b) + ") OR (player_id=" +
                     std::to_string(b) + " AND friend_player_id=" + std::to_string(a) + ")",
                 false) ||
        !ExecSql(conn.get(),
                 "UPDATE friend_request SET status=" + std::to_string(kCanceled) + ",updated_at=" +
                     std::to_string(now) + " WHERE status=" + std::to_string(kPending) +
                     " AND ((from_player_id=" + std::to_string(a) + " AND to_player_id=" +
                     std::to_string(b) + ") OR (from_player_id=" + std::to_string(b) +
                     " AND to_player_id=" + std::to_string(a) + "))",
                 false)) {
        RollbackAndFail(conn.get(), rsp, "ERR_INTERNAL", "block update failed");
        return;
    }
    rsp->set_peer_player_id(b);
    if (was_friend == SqlBool::Yes)
        rsp->set_notify_kind("removed");
    Ok(rsp);
    if (!SaveIdempotency(conn.get(), a, req.idempotency_key(), "BLOCK", *rsp)) {
        RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "idempotency save failed");
        return;
    }
    if (!conn->commit()) {
        RollbackAndFail(conn.get(), rsp, "ERR_INTERNAL", "commit failed");
    }
}

void FriendStore::Unblock(const gdb::FriendOpReq &req, gdb::FriendOpRsp *rsp) {
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn) {
        Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "mysql unavailable");
        return;
    }
    if (TakeIdempotency(conn.get(), req.actor_player_id(), req.idempotency_key(), "UNBLOCK",
                        req.target_player_id(), 0, rsp))
        return;
    const uint64_t a = req.actor_player_id();
    const uint64_t b = req.target_player_id();
    if (b == 0) {
        Fail(rsp, "ERR_INVALID_ARGUMENT", "target required");
        return;
    }
    if (!conn->begin()) {
        Fail(rsp, "ERR_INTERNAL", "begin failed");
        return;
    }
    if (!ExecSql(conn.get(),
                 "DELETE FROM friend_block WHERE player_id=" + std::to_string(a) +
                     " AND blocked_player_id=" + std::to_string(b),
                 false)) {
        RollbackAndFail(conn.get(), rsp, "ERR_INTERNAL", "unblock failed");
        return;
    }
    rsp->set_peer_player_id(b);
    Ok(rsp);
    if (!SaveIdempotency(conn.get(), a, req.idempotency_key(), "UNBLOCK", *rsp) ||
        !conn->commit()) {
        RollbackAndFail(conn.get(), rsp, "ERR_DEPENDENCY_UNAVAILABLE", "unblock commit failed");
    }
}
