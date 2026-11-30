/**
 * @file PlayerItemStore.cpp
 * @brief player_item 插入与建表
 */

#include "PlayerItemStore.h"

#include "Connection.h"
#include "ConnectionPool.h"
#include "Logging.h"

#include <mysql/mysql.h>

#include <cstdio>
#include <mutex>
#include <map>
#include <sstream>

namespace {

std::mutex g_mu;

struct MysqlResGuard {
    MYSQL_RES *res = nullptr;
    explicit MysqlResGuard(MYSQL_RES *r)
        : res(r) {}
    ~MysqlResGuard() {
        if (res)
            mysql_free_result(res);
    }
    MysqlResGuard(const MysqlResGuard &) = delete;
    MysqlResGuard &operator=(const MysqlResGuard &) = delete;
};

/** 转义 SQL 字符串中的 \ 和 '，防止拼接注入 */
std::string SqlEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '\\' || c == '\'')
            out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

}  // namespace

PlayerItemStore &PlayerItemStore::Instance() {
    static PlayerItemStore g;
    return g;
}

bool PlayerItemStore::EnsureTable() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (table_ready_)
        return true;
    if (!ConnectionPool::getconnectionPool()->isInitialized()) {
        available_ = false;
        return false;
    }
    available_ = true;

    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn)
        return false;

    // 每条发放记录一行；id 为道具实例唯一 ID，非配置表 item_id
    const char *sql = "CREATE TABLE IF NOT EXISTS player_item ("
                      "id BIGINT AUTO_INCREMENT PRIMARY KEY,"
                      "player_id BIGINT NOT NULL,"
                      "item_id BIGINT NOT NULL,"
                      "count INT NOT NULL DEFAULT 1,"
                      "create_time DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,"
                      "expire_time DATETIME NULL,"
                      "extra_data JSON,"
                      "KEY idx_player_item (player_id, item_id)"
                      ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4";
    if (!conn->update(sql))
        return false;
    table_ready_ = true;
    LOG_INFO << "PlayerItemStore: table player_item ready";
    return true;
}

bool PlayerItemStore::Insert(uint64_t player_id, uint64_t item_id, uint32_t count,
                             int64_t expire_time_sec, const std::string &extra_data,
                             uint64_t *instance_id) {
    if (!instance_id || count == 0)
        return false;
    if (!EnsureTable())
        return false;

    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn)
        return false;

    std::string extra = extra_data.empty() ? "{\"source\":\"grant_item\"}" : extra_data;

    std::ostringstream sql;
    sql << "INSERT INTO player_item (player_id,item_id,count,extra_data";
    if (expire_time_sec > 0)
        sql << ",expire_time";
    sql << ") VALUES (" << player_id << "," << item_id << "," << count << ",'" << SqlEscape(extra)
        << "'";
    if (expire_time_sec > 0)
        sql << ",FROM_UNIXTIME(" << expire_time_sec << ")";
    sql << ")";

    if (!conn->update(sql.str()))
        return false;

    // 取 AUTO_INCREMENT，作为 GrantItemRsp.instance_id（队列入库时客户端多为 0）
    MysqlResGuard res(conn->query("SELECT LAST_INSERT_ID() AS id"));
    if (!res.res)
        return false;
    MYSQL_ROW row = mysql_fetch_row(res.res);
    if (!row || !row[0])
        return false;
    *instance_id = static_cast<uint64_t>(std::strtoull(row[0], nullptr, 10));
    return *instance_id > 0;
}

bool PlayerItemStore::InsertOnConnection(Connection *conn, uint64_t player_id, uint64_t item_id,
                                         uint32_t count, int64_t expire_time_sec,
                                         const std::string &extra_data, uint64_t *instance_id) {
    if (!conn || !instance_id || count == 0)
        return false;
    if (!EnsureTable())
        return false;

    std::string extra = extra_data.empty() ? "{\"source\":\"mail_claim\"}" : extra_data;
    std::ostringstream sql;
    sql << "INSERT INTO player_item (player_id,item_id,count,extra_data";
    if (expire_time_sec > 0)
        sql << ",expire_time";
    sql << ") VALUES (" << player_id << "," << item_id << "," << count << ",'" << SqlEscape(extra)
        << "'";
    if (expire_time_sec > 0)
        sql << ",FROM_UNIXTIME(" << expire_time_sec << ")";
    sql << ")";
    if (!conn->update(sql.str()))
        return false;

    MysqlResGuard res(conn->query("SELECT LAST_INSERT_ID() AS id"));
    if (!res.res)
        return false;
    MYSQL_ROW row = mysql_fetch_row(res.res);
    if (!row || !row[0])
        return false;
    *instance_id = static_cast<uint64_t>(std::strtoull(row[0], nullptr, 10));
    return *instance_id > 0;
}

bool PlayerItemStore::SetCount(uint64_t player_id, uint64_t item_id, uint32_t count) {
    if (player_id == 0 || item_id == 0)
        return false;
    if (!EnsureTable())
        return false;
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn)
        return false;

    std::ostringstream find;
    find << "SELECT MIN(id) FROM player_item WHERE player_id=" << player_id
         << " AND item_id=" << item_id;
    uint64_t keep_id = 0;
    {
        MysqlResGuard found(conn->query(find.str()));
        if (!found.res)
            return false;
        MYSQL_ROW row = mysql_fetch_row(found.res);
        if (row && row[0])
            keep_id = static_cast<uint64_t>(std::strtoull(row[0], nullptr, 10));
    }

    if (keep_id == 0) {
        if (count == 0)
            return true;
        uint64_t instance_id = 0;
        return InsertOnConnection(conn.get(), player_id, item_id, count, 0,
                                  "{\"source\":\"snapshot\"}", &instance_id);
    }

    std::ostringstream drop;
    drop << "DELETE FROM player_item WHERE player_id=" << player_id << " AND item_id=" << item_id
         << " AND id<>" << keep_id;
    if (!conn->update(drop.str()))
        return false;

    std::ostringstream upd;
    upd << "UPDATE player_item SET count = " << count << " WHERE player_id = " << player_id
        << " AND item_id = " << item_id;
    return conn->update(upd.str());
}

bool PlayerItemStore::LoadInventoryAggregate(uint64_t player_id,
                                             std::map<uint32_t, uint32_t> *out) {
    if (!out || player_id == 0)
        return false;
    out->clear();
    if (!EnsureTable())
        return false;
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn)
        return false;
    std::ostringstream sql;
    sql << "SELECT item_id, SUM(count) FROM player_item WHERE player_id=" << player_id
        << " AND (expire_time IS NULL OR expire_time > NOW()) GROUP BY item_id";
    MysqlResGuard res(conn->query(sql.str()));
    if (!res.res)
        return false;
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(res.res)) != nullptr) {
        if (!row[0] || !row[1])
            continue;
        const uint32_t item_id = static_cast<uint32_t>(std::strtoul(row[0], nullptr, 10));
        const uint32_t count = static_cast<uint32_t>(std::strtoul(row[1], nullptr, 10));
        if (item_id > 0 && count > 0)
            (*out)[item_id] = count;
    }
    return true;
}
