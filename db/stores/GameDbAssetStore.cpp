/**
 * @file GameDbAssetStore.cpp
 * @brief 表结构、元数据、背包读取和幂等结果查询。
 */

#include "GameDbAssetStore.h"
#include "GameDbAssetInternal.h"

#include "ConnectionPool.h"
#include "EconomyLedger.h"
#include "Logging.h"
#include "PlayerItemStore.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace asset_store_internal {

int64_t NowSec() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

std::string Fnv1aHex(const std::string &s) {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)h);
    return buf;
}

}  // namespace asset_store_internal

namespace {

constexpr size_t kMaxIdempotencyKeyLen = 128;

// 旧库补列前探测元数据。查询失败时沿用原有处理，仍尝试执行 ALTER。
bool HasAssetColumn(Connection *conn, const char *query) {
    MYSQL_RES *cols = conn->query(query);
    if (!cols)
        return false;
    MYSQL_ROW row = mysql_fetch_row(cols);
    const bool present = row && row[0] && std::atoi(row[0]) > 0;
    mysql_free_result(cols);
    return present;
}

}  // namespace

bool GameDbAssetStore::ValidateIdempotencyKey(const std::string &key, std::string *err) {
    if (key.empty()) {
        if (err)
            *err = "idempotency_key empty";
        return false;
    }
    if (key.size() > kMaxIdempotencyKeyLen) {
        if (err)
            *err = "idempotency_key too long";
        return false;
    }
    for (unsigned char c : key) {
        if (c < 0x20 || c == 0x7f) {
            if (err)
                *err = "idempotency_key has control chars";
            return false;
        }
    }
    return true;
}

GameDbAssetStore &GameDbAssetStore::Instance() {
    static GameDbAssetStore g;
    return g;
}

bool GameDbAssetStore::EnsureTables() {
    if (tables_ready_)
        return available_;
    auto pool = ConnectionPool::getconnectionPool();
    if (!pool || !pool->isInitialized()) {
        available_ = false;
        return false;
    }
    auto conn = pool->getConnection();
    if (!conn) {
        available_ = false;
        return false;
    }
    const char *meta = "CREATE TABLE IF NOT EXISTS player_asset_meta ("
                       "player_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,"
                       "asset_version BIGINT UNSIGNED NOT NULL DEFAULT 1,"
                       "updated_at BIGINT NOT NULL DEFAULT 0"
                       ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4";
    const char *idem = "CREATE TABLE IF NOT EXISTS player_asset_idem ("
                       "idempotency_key VARCHAR(128) NOT NULL PRIMARY KEY,"
                       "player_id BIGINT UNSIGNED NOT NULL,"
                       "ok TINYINT NOT NULL,"
                       "error_code VARCHAR(64) NOT NULL DEFAULT '',"
                       "message VARCHAR(256) NOT NULL DEFAULT '',"
                       "asset_version BIGINT UNSIGNED NOT NULL DEFAULT 0,"
                       "remain_count INT UNSIGNED NOT NULL DEFAULT 0,"
                       "operation_type VARCHAR(32) NOT NULL DEFAULT '',"
                       "request_hash VARCHAR(128) NOT NULL DEFAULT '',"
                       "created_at BIGINT NOT NULL,"
                       "KEY idx_player_op (player_id, operation_type)"
                       ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4";
    const char *bag = "CREATE TABLE IF NOT EXISTS player_asset_bag ("
                      "player_id BIGINT UNSIGNED NOT NULL,"
                      "item_id INT UNSIGNED NOT NULL,"
                      "count INT UNSIGNED NOT NULL DEFAULT 0,"
                      "PRIMARY KEY (player_id, item_id)"
                      ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4";
    available_ = conn->update(meta) && conn->update(idem) && conn->update(bag);
    // 兼容旧表：仅当缺列时补齐（避免重复 ALTER 抢元数据锁）
    {
        if (!HasAssetColumn(conn.get(),
            "SELECT COUNT(*) FROM information_schema.COLUMNS WHERE TABLE_SCHEMA=DATABASE() "
            "AND TABLE_NAME='player_asset_idem' AND COLUMN_NAME='operation_type'"))
            conn->update("ALTER TABLE player_asset_idem ADD COLUMN operation_type VARCHAR(32) NOT "
                         "NULL DEFAULT ''");
        if (!HasAssetColumn(conn.get(),
            "SELECT COUNT(*) FROM information_schema.COLUMNS WHERE TABLE_SCHEMA=DATABASE() "
            "AND TABLE_NAME='player_asset_idem' AND COLUMN_NAME='request_hash'"))
            conn->update("ALTER TABLE player_asset_idem ADD COLUMN request_hash VARCHAR(128) NOT "
                         "NULL DEFAULT ''");
    }
    tables_ready_ = available_;
    if (available_)
        LOG_INFO << "GameDbAssetStore tables ready";
    PlayerItemStore::Instance().EnsureTable();
    EconomyLedger::Instance().EnsureTable();
    return available_;
}

bool GameDbAssetStore::LoadMeta(uint64_t player_id, uint64_t *version, bool *exists) {
    if (!EnsureTables() || !version || !exists)
        return false;
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn)
        return false;
    char sql[256];
    std::snprintf(sql, sizeof(sql),
                  "SELECT asset_version FROM player_asset_meta WHERE player_id=%llu",
                  (unsigned long long)player_id);
    MYSQL_RES *res = conn->query(sql);
    if (!res)
        return false;
    MYSQL_ROW row = mysql_fetch_row(res);
    if (!row || !row[0]) {
        mysql_free_result(res);
        *exists = false;
        *version = 0;
        return true;
    }
    *exists = true;
    *version = std::strtoull(row[0], nullptr, 10);
    mysql_free_result(res);
    return true;
}

bool GameDbAssetStore::LoadInventory(uint64_t player_id, std::map<uint32_t, uint32_t> *bag,
                                     uint64_t *version) {
    if (!EnsureTables() || !bag)
        return false;
    bag->clear();
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn)
        return false;
    // meta + bag 同一连接事务读取，避免双源/跨连接撕裂
    if (!conn->begin())
        return false;
    uint64_t ver = 1;
    {
        char sql[256];
        std::snprintf(sql, sizeof(sql),
                      "SELECT asset_version FROM player_asset_meta WHERE player_id=%llu",
                      (unsigned long long)player_id);
        MYSQL_RES *res = conn->query(sql);
        if (!res) {
            conn->rollback();
            return false;
        }
        MYSQL_ROW row = mysql_fetch_row(res);
        if (row && row[0])
            ver = std::strtoull(row[0], nullptr, 10);
        mysql_free_result(res);
    }
    {
        char sql[256];
        std::snprintf(sql, sizeof(sql),
                      "SELECT item_id,count FROM player_asset_bag WHERE player_id=%llu AND count>0",
                      (unsigned long long)player_id);
        MYSQL_RES *res = conn->query(sql);
        if (!res) {
            conn->rollback();
            return false;
        }
        while (MYSQL_ROW row = mysql_fetch_row(res)) {
            if (row[0] && row[1])
                (*bag)[static_cast<uint32_t>(std::strtoul(row[0], nullptr, 10))] =
                    static_cast<uint32_t>(std::strtoul(row[1], nullptr, 10));
        }
        mysql_free_result(res);
    }
    if (!conn->commit()) {
        conn->rollback();
        return false;
    }
    if (version)
        *version = ver;
    return true;
}

bool GameDbAssetStore::QueryOperationResult(uint64_t player_id, const std::string &idempotency_key,
                                            const std::string &operation_type,
                                            OperationQuery *out) {
    if (!out)
        return false;
    *out = OperationQuery{};
    out->status = "NOT_FOUND";
    if (!EnsureTables() || player_id == 0 || idempotency_key.empty())
        return false;
    if (!ValidateIdempotencyKey(idempotency_key, nullptr))
        return false;
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn)
        return false;
    const std::string esc_key = conn->EscapeSql(idempotency_key);
    char q[640];
    std::snprintf(q, sizeof(q),
                  "SELECT ok,error_code,message,asset_version,remain_count,request_hash,"
                  "operation_type,player_id FROM player_asset_idem WHERE idempotency_key='%s'",
                  esc_key.c_str());
    MYSQL_RES *res = conn->query(q);
    if (!res)
        return false;
    MYSQL_ROW row = mysql_fetch_row(res);
    if (!row) {
        mysql_free_result(res);
        out->found = false;
        out->status = "NOT_FOUND";
        return true;
    }
    const uint64_t pid = row[7] ? std::strtoull(row[7], nullptr, 10) : 0;
    const std::string op = row[6] ? row[6] : "";
    if (pid != player_id || (!operation_type.empty() && !op.empty() && op != operation_type)) {
        mysql_free_result(res);
        out->found = false;
        out->status = "NOT_FOUND";
        return true;
    }
    out->found = true;
    out->completed_ok = row[0] && std::atoi(row[0]) != 0;
    out->error_code = row[1] ? row[1] : "";
    out->message = row[2] ? row[2] : "";
    out->asset_version = row[3] ? std::strtoull(row[3], nullptr, 10) : 0;
    out->remain_count = row[4] ? static_cast<uint32_t>(std::strtoul(row[4], nullptr, 10)) : 0;
    out->request_hash = row[5] ? row[5] : "";
    out->operation_type = op;
    if (out->completed_ok) {
        out->status = "SUCCEEDED";
    } else if (out->error_code == "IN_PROGRESS") {
        out->status = "IN_PROGRESS";
    } else {
        out->status = "FAILED";
    }
    mysql_free_result(res);
    return true;
}
