/**
 * @file FriendStore.cpp
 * @brief 好友操作分发、只读查询、过期清理和共用 SQL 辅助函数。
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

namespace friend_store_internal {

int64_t NowUnix() {
    return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                    std::chrono::system_clock::now().time_since_epoch())
                                    .count());
}

int FriendCap() { return FriendStoreMaxCount(); }
int BlockCap() { return FriendStoreBlockMaxCount(); }
int PendingCap() { return FriendRequestMaxPending(); }
int ExpireDays() { return FriendRequestExpireDays(); }

void Fail(gdb::FriendOpRsp *rsp, const char *code, const char *msg) {
    if (!rsp)
        return;
    rsp->set_ok(false);
    rsp->set_error_code(code);
    rsp->set_message(msg);
}

// 只合并连续的回滚与错误填充。是否记录幂等结果仍由各业务分支决定。
void RollbackAndFail(Connection *conn, gdb::FriendOpRsp *rsp, const char *code, const char *msg) {
    conn->rollback();
    Fail(rsp, code, msg);
}

void Ok(gdb::FriendOpRsp *rsp) {
    rsp->set_ok(true);
    rsp->set_error_code("OK");
    rsp->set_message("ok");
}

uint64_t ParseU64(const char *s) {
    if (!s)
        return 0;
    return static_cast<uint64_t>(std::strtoull(s, nullptr, 10));
}

int64_t CountSql(Connection *conn, const std::string &sql) {
    MYSQL_RES *res = conn->query(sql);
    if (!res)
        return -1;
    MYSQL_ROW row = mysql_fetch_row(res);
    const int64_t n = row && row[0] ? static_cast<int64_t>(std::strtoll(row[0], nullptr, 10)) : 0;
    mysql_free_result(res);
    return n;
}

bool LoadProfile(Connection *conn, uint64_t pid, gdb::FriendBriefDb *out) {
    if (!out || pid == 0)
        return false;
    std::ostringstream os;
    os << "SELECT player_id,player_name FROM player_profile WHERE player_id=" << pid << " LIMIT 1";
    MYSQL_RES *res = conn->query(os.str());
    if (!res)
        return false;
    MYSQL_ROW row = mysql_fetch_row(res);
    const bool ok = row && row[0];
    if (ok) {
        out->set_player_id(ParseU64(row[0]));
        out->set_name(row[1] ? row[1] : "");
    }
    mysql_free_result(res);
    return ok;
}

bool LoadProfileByName(Connection *conn, const std::string &name, gdb::FriendBriefDb *out,
                       bool *ambiguous) {
    if (ambiguous)
        *ambiguous = false;
    if (!out || name.empty())
        return false;
    const std::string lit = conn->EscapeSql(name);
    MYSQL_RES *res = conn->query(
        "SELECT player_id,player_name FROM player_profile WHERE player_name='" + lit + "' LIMIT 3");
    if (!res)
        return false;
    struct Hit {
        uint64_t id = 0;
        std::string name;
    };
    std::vector<Hit> hits;
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(res))) {
        Hit hit;
        hit.id = ParseU64(row[0]);
        hit.name = row[1] ? row[1] : "";
        if (hit.id != 0)
            hits.push_back(std::move(hit));
    }
    mysql_free_result(res);
    if (hits.size() >= 2) {
        if (ambiguous)
            *ambiguous = true;
        return false;
    }
    if (hits.size() != 1)
        return false;
    out->set_player_id(hits[0].id);
    out->set_name(hits[0].name);
    return true;
}

SqlBool QueryExists(Connection *conn, const std::string &sql) {
    if (!conn)
        return SqlBool::Error;
    MYSQL_RES *res = conn->query(sql);
    if (!res)
        return SqlBool::Error;
    const bool y = mysql_fetch_row(res) != nullptr;
    mysql_free_result(res);
    return y ? SqlBool::Yes : SqlBool::No;
}

SqlBool Blocked(Connection *conn, uint64_t a, uint64_t b) {
    std::ostringstream os;
    os << "SELECT 1 FROM friend_block WHERE player_id=" << a << " AND blocked_player_id=" << b
       << " LIMIT 1";
    return QueryExists(conn, os.str());
}

SqlBool IsFriend(Connection *conn, uint64_t a, uint64_t b) {
    std::ostringstream os;
    os << "SELECT 1 FROM friend_relation WHERE player_id=" << a << " AND friend_player_id=" << b
       << " LIMIT 1";
    return QueryExists(conn, os.str());
}

bool ExecSql(Connection *conn, const std::string &sql, bool require_rows) {
    if (!conn || !conn->update(sql))
        return false;
    if (!require_rows)
        return true;
    return mysql_affected_rows(conn->raw()) > 0;
}

int64_t PendingId(Connection *conn, uint64_t from, uint64_t to, int64_t now, bool lock) {
    std::ostringstream os;
    os << "SELECT request_id FROM friend_request WHERE from_player_id=" << from
       << " AND to_player_id=" << to << " AND status=" << kPending << " AND expire_at>=" << now
       << " LIMIT 1";
    if (lock)
        os << " FOR UPDATE";
    MYSQL_RES *res = conn->query(os.str());
    if (!res)
        return -1;
    MYSQL_ROW row = mysql_fetch_row(res);
    const int64_t id = row && row[0] ? static_cast<int64_t>(ParseU64(row[0])) : 0;
    mysql_free_result(res);
    return id;
}

enum class IdemHit { Miss, Hit, Conflict, Error };

IdemHit LoadIdempotency(Connection *conn, uint64_t actor, const std::string &key,
                        const std::string &op, uint64_t subject, uint64_t request_id,
                        const std::string &subject_name, gdb::FriendOpRsp *rsp) {
    if (!conn || !rsp || key.empty() || actor == 0)
        return IdemHit::Error;
    const std::string lit = conn->EscapeSql(key);
    std::ostringstream os;
    os << "SELECT op,error_code,request_id,peer_player_id,subject_name FROM friend_op_idempotency "
          "WHERE actor_player_id="
       << actor << " AND idempotency_key='" << lit << "' LIMIT 1";
    MYSQL_RES *res = conn->query(os.str());
    if (!res)
        return IdemHit::Error;
    MYSQL_ROW row = mysql_fetch_row(res);
    if (!row) {
        mysql_free_result(res);
        return IdemHit::Miss;
    }
    const std::string stored_op = row[0] ? row[0] : "";
    const std::string stored_code = row[1] ? row[1] : "OK";
    const uint64_t stored_req = ParseU64(row[2]);
    const uint64_t stored_peer = ParseU64(row[3]);
    const std::string stored_name = row[4] ? row[4] : "";
    mysql_free_result(res);
    if (stored_op != op)
        return IdemHit::Conflict;
    if (request_id != 0 && stored_req != 0 && request_id != stored_req)
        return IdemHit::Conflict;
    if (subject != 0 && stored_peer != 0) {
        if (subject != stored_peer)
            return IdemHit::Conflict;
    } else if (!subject_name.empty() && !stored_name.empty() && subject_name != stored_name) {
        return IdemHit::Conflict;
    } else if (subject != 0 && stored_peer == 0 &&
               (stored_name.empty() || subject_name != stored_name)) {
        return IdemHit::Conflict;
    } else if (subject == 0 && stored_peer != 0 && !subject_name.empty()) {
        return IdemHit::Conflict;
    } else if (subject == 0 && stored_peer == 0 && stored_name.empty() && !subject_name.empty()) {
        return IdemHit::Conflict;
    }
    rsp->set_idempotent_hit(true);
    rsp->set_error_code(stored_code);
    rsp->set_ok(stored_code == "OK");
    rsp->set_message(stored_code == "OK" ? "ok" : stored_code);
    rsp->set_request_id(stored_req);
    rsp->set_peer_player_id(stored_peer);
    return IdemHit::Hit;
}

bool TakeIdempotency(Connection *conn, uint64_t actor, const std::string &key,
                     const std::string &op, uint64_t subject, uint64_t request_id,
                     gdb::FriendOpRsp *rsp, const std::string &subject_name) {
    if (key.empty())
        return false;
    const IdemHit hit =
        LoadIdempotency(conn, actor, key, op, subject, request_id, subject_name, rsp);
    if (hit == IdemHit::Miss)
        return false;
    if (hit == IdemHit::Hit)
        return true;
    if (hit == IdemHit::Conflict)
        Fail(rsp, "ERR_INVALID_ARGUMENT", "idempotency key reused");
    else
        Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "idempotency lookup failed");
    return true;
}

bool SaveIdempotency(Connection *conn, uint64_t actor, const std::string &key,
                     const std::string &op, const gdb::FriendOpRsp &rsp,
                     const std::string &subject_name) {
    if (!conn || key.empty() || actor == 0)
        return true;
    const std::string k = conn->EscapeSql(key);
    const std::string o = conn->EscapeSql(op);
    const std::string c = conn->EscapeSql(rsp.error_code().empty() ? "OK" : rsp.error_code());
    const std::string n = conn->EscapeSql(subject_name);
    std::ostringstream os;
    os << "INSERT IGNORE INTO friend_op_idempotency(actor_player_id,idempotency_key,op,error_code,"
          "request_id,peer_player_id,subject_name,created_at) VALUES("
       << actor << ",'" << k << "','" << o << "','" << c << "'," << rsp.request_id() << ","
       << rsp.peer_player_id() << ",'" << n << "'," << NowUnix() << ")";
    if (!conn->update(os.str()))
        return false;
    return mysql_affected_rows(conn->raw()) > 0;
}

void PersistIdem(Connection *conn, uint64_t actor, const std::string &key, const std::string &op,
                 gdb::FriendOpRsp *rsp, const std::string &subject_name) {
    if (!rsp || key.empty())
        return;
    if (!SaveIdempotency(conn, actor, key, op, *rsp, subject_name))
        Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "idempotency save failed");
}

}  // namespace friend_store_internal

using namespace friend_store_internal;

namespace {

uint32_t PageSize(const gdb::FriendOpReq &req, uint32_t defv, uint32_t cap) {
    uint32_t n = req.page_size() == 0 ? defv : req.page_size();
    if (n > cap)
        n = cap;
    if (n == 0)
        n = defv;
    return n;
}

uint64_t CursorId(const std::string &c) {
    if (c.empty())
        return 0;
    return ParseU64(c.c_str());
}

void FillBrief(gdb::FriendBriefDb *dst, uint64_t pid, const std::string &name,
               const std::string &remark) {
    dst->set_player_id(pid);
    dst->set_name(name);
    dst->set_remark(remark);
}

int ExpireStaleRequestsImpl(int limit) {
    if (limit <= 0)
        limit = 200;
    if (limit > 1000)
        limit = 1000;
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn)
        return 0;
    const int64_t now = NowUnix();
    std::ostringstream sql;
    sql << "UPDATE friend_request SET status=" << kExpired << ",updated_at=" << now
        << " WHERE status=" << kPending << " AND expire_at<" << now << " LIMIT " << limit;
    if (!conn->update(sql.str()))
        return 0;
    const auto n = mysql_affected_rows(conn->raw());
    if (n == static_cast<my_ulonglong>(-1))
        return 0;
    return static_cast<int>(n);
}

}  // namespace

FriendStore &FriendStore::Instance() {
    static FriendStore g;
    return g;
}

bool FriendStore::EnsureTables() {
    auto *pool = ConnectionPool::getconnectionPool();
    if (!pool || !pool->isInitialized())
        return false;
    auto conn = pool->getConnection();
    if (!conn)
        return false;
    (void)conn;
    return true;
}

void FriendStore::Execute(const gdb::FriendOpReq &req, gdb::FriendOpRsp *rsp) {
    if (!rsp)
        return;
    rsp->Clear();
    if (req.actor_player_id() == 0) {
        Fail(rsp, "ERR_UNAUTHENTICATED", "actor required");
        return;
    }
    if (req.idempotency_key().size() > 96) {
        Fail(rsp, "ERR_INVALID_ARGUMENT", "idempotency_key too long");
        return;
    }
    auto *pool = ConnectionPool::getconnectionPool();
    if (!pool || !pool->isInitialized()) {
        Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "mysql unavailable");
        return;
    }
    const std::string &op = req.op();
    if (op == "LIST")
        ListFriends(req, rsp);
    else if (op == "SEARCH")
        Search(req, rsp);
    else if (op == "APPLY")
        Apply(req, rsp);
    else if (op == "REQUEST_LIST")
        RequestList(req, rsp);
    else if (op == "ACCEPT")
        Accept(req, rsp);
    else if (op == "REJECT")
        Reject(req, rsp);
    else if (op == "DELETE")
        DeleteFriend(req, rsp);
    else if (op == "BLOCK")
        Block(req, rsp);
    else if (op == "BLOCK_GATE")
        BlockGate(req, rsp);
    else if (op == "UNBLOCK")
        Unblock(req, rsp);
    else if (op == "BLOCK_LIST")
        BlockList(req, rsp);
    else
        Fail(rsp, "ERR_INVALID_ARGUMENT", "unknown friend op");
}

void FriendStore::ListFriends(const gdb::FriendOpReq &req, gdb::FriendOpRsp *rsp) {
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn) {
        Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "mysql unavailable");
        return;
    }
    const uint64_t after = CursorId(req.cursor());
    const uint32_t lim =
        PageSize(req, static_cast<uint32_t>(FriendCap()), static_cast<uint32_t>(FriendCap()));
    std::ostringstream os;
    os << "SELECT r.friend_player_id,IFNULL(p.player_name,''),r.remark FROM friend_relation r "
          "LEFT JOIN player_profile p ON p.player_id=r.friend_player_id WHERE r.player_id="
       << req.actor_player_id();
    if (after != 0)
        os << " AND r.friend_player_id>" << after;
    os << " ORDER BY r.friend_player_id ASC LIMIT " << (lim + 1);
    MYSQL_RES *res = conn->query(os.str());
    if (!res) {
        Fail(rsp, "ERR_INTERNAL", "list query failed");
        return;
    }
    std::vector<std::tuple<uint64_t, std::string, std::string>> rows;
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(res))) {
        rows.emplace_back(ParseU64(row[0]), row[1] ? row[1] : "", row[2] ? row[2] : "");
    }
    mysql_free_result(res);
    const int64_t total =
        CountSql(conn.get(), "SELECT COUNT(*) FROM friend_relation WHERE player_id=" +
                                 std::to_string(req.actor_player_id()));
    if (total < 0) {
        Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "count failed");
        return;
    }
    bool more = rows.size() > lim;
    if (more)
        rows.resize(lim);
    for (const auto &t : rows) {
        FillBrief(rsp->add_friends(), std::get<0>(t), std::get<1>(t), std::get<2>(t));
    }
    if (more && !rows.empty())
        rsp->set_next_cursor(std::to_string(std::get<0>(rows.back())));
    rsp->set_friend_n(static_cast<uint32_t>(total));
    rsp->set_friend_cap(static_cast<uint32_t>(FriendCap()));
    Ok(rsp);
}

void FriendStore::Search(const gdb::FriendOpReq &req, gdb::FriendOpRsp *rsp) {
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn) {
        Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "mysql unavailable");
        return;
    }
    gdb::FriendBriefDb brief;
    if (req.target_player_id() != 0) {
        if (!LoadProfile(conn.get(), req.target_player_id(), &brief)) {
            Fail(rsp, "ERR_PLAYER_NOT_FOUND", "not found");
            return;
        }
    } else if (!req.exact_name().empty()) {
        bool amb = false;
        if (!LoadProfileByName(conn.get(), req.exact_name(), &brief, &amb)) {
            Fail(rsp, amb ? "ERR_NAME_AMBIGUOUS" : "ERR_PLAYER_NOT_FOUND",
                 amb ? "ambiguous" : "not found");
            return;
        }
    } else {
        Fail(rsp, "ERR_INVALID_ARGUMENT", "target required");
        return;
    }
    const uint64_t a = req.actor_player_id();
    const uint64_t b = brief.player_id();
    const SqlBool blocked = Blocked(conn.get(), a, b);
    const SqlBool friends = IsFriend(conn.get(), a, b);
    if (blocked == SqlBool::Error || friends == SqlBool::Error) {
        Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "lookup failed");
        return;
    }
    int rel = 0;
    if (blocked == SqlBool::Yes)
        rel = 4;
    else if (friends == SqlBool::Yes)
        rel = 1;
    else {
        const int64_t now = NowUnix();
        const int64_t out = PendingId(conn.get(), a, b, now, false);
        const int64_t in = PendingId(conn.get(), b, a, now, false);
        if (out < 0 || in < 0) {
            Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "lookup failed");
            return;
        }
        if (out > 0)
            rel = 2;
        else if (in > 0)
            rel = 3;
    }
    *rsp->mutable_player() = brief;
    rsp->set_relation(rel);
    rsp->set_peer_player_id(b);
    Ok(rsp);
}

void FriendStore::RequestList(const gdb::FriendOpReq &req, gdb::FriendOpRsp *rsp) {
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn) {
        Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "mysql unavailable");
        return;
    }
    const int64_t now = NowUnix();
    const uint64_t after = CursorId(req.cursor());
    const uint32_t lim = PageSize(req, 20, 50);
    std::ostringstream os;
    os << "SELECT r.request_id,r.from_player_id,IFNULL(p.player_name,''),r.created_at,r.expire_at "
          "FROM friend_request r LEFT JOIN player_profile p ON p.player_id=r.from_player_id "
          "WHERE r.to_player_id="
       << req.actor_player_id() << " AND r.status=" << kPending << " AND r.expire_at>=" << now;
    if (after != 0)
        os << " AND r.request_id<" << after;
    os << " ORDER BY r.request_id DESC LIMIT " << (lim + 1);
    MYSQL_RES *res = conn->query(os.str());
    if (!res) {
        Fail(rsp, "ERR_INTERNAL", "request list failed");
        return;
    }
    std::vector<gdb::FriendRequestDb> rows;
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(res))) {
        gdb::FriendRequestDb it;
        it.set_request_id(ParseU64(row[0]));
        it.mutable_applicant()->set_player_id(ParseU64(row[1]));
        it.mutable_applicant()->set_name(row[2] ? row[2] : "");
        it.set_created_at(ParseU64(row[3]));
        it.set_expire_at(ParseU64(row[4]));
        rows.push_back(it);
    }
    mysql_free_result(res);
    bool more = rows.size() > lim;
    if (more)
        rows.resize(lim);
    for (auto &it : rows)
        *rsp->add_requests() = it;
    if (more && !rows.empty())
        rsp->set_next_cursor(std::to_string(rows.back().request_id()));
    Ok(rsp);
}

void FriendStore::BlockList(const gdb::FriendOpReq &req, gdb::FriendOpRsp *rsp) {
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn) {
        Fail(rsp, "ERR_DEPENDENCY_UNAVAILABLE", "mysql unavailable");
        return;
    }
    const uint64_t after = CursorId(req.cursor());
    const uint32_t lim =
        PageSize(req, static_cast<uint32_t>(BlockCap()), static_cast<uint32_t>(BlockCap()));
    std::ostringstream os;
    os << "SELECT b.blocked_player_id,IFNULL(p.player_name,'') FROM friend_block b LEFT JOIN "
          "player_profile p ON p.player_id=b.blocked_player_id WHERE b.player_id="
       << req.actor_player_id();
    if (after != 0)
        os << " AND b.blocked_player_id>" << after;
    os << " ORDER BY b.blocked_player_id ASC LIMIT " << (lim + 1);
    MYSQL_RES *res = conn->query(os.str());
    if (!res) {
        Fail(rsp, "ERR_INTERNAL", "block list failed");
        return;
    }
    std::vector<std::pair<uint64_t, std::string>> rows;
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(res)))
        rows.emplace_back(ParseU64(row[0]), row[1] ? row[1] : "");
    mysql_free_result(res);
    bool more = rows.size() > lim;
    if (more)
        rows.resize(lim);
    for (const auto &p : rows)
        FillBrief(rsp->add_friends(), p.first, p.second, "");
    if (more && !rows.empty())
        rsp->set_next_cursor(std::to_string(rows.back().first));
    Ok(rsp);
}

int FriendStore::ExpireStaleRequests(int limit) { return ExpireStaleRequestsImpl(limit); }
