/**
 * @file EconomyLedger.cpp
 * @brief 经济产消账本流水实现（同事务 MySQL INSERT + 内存环 + 结构化 JSONL）
 */

#include "EconomyLedger.h"

#include "ConnectionPool.h"
#include "Logging.h"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <json/json.h>

namespace {

constexpr const char *kCreateEconomyLedgerSql =
    "CREATE TABLE IF NOT EXISTS economy_ledger ("
    "  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY,"
    "  ts_unix_ms BIGINT NOT NULL,"
    "  player_id BIGINT UNSIGNED NOT NULL,"
    "  asset_type VARCHAR(16) NOT NULL DEFAULT 'ITEM',"
    "  asset_id INT UNSIGNED NOT NULL,"
    "  delta BIGINT NOT NULL,"
    "  balance_before BIGINT UNSIGNED NOT NULL,"
    "  balance_after BIGINT UNSIGNED NOT NULL,"
    "  asset_version BIGINT UNSIGNED NOT NULL DEFAULT 0,"
    "  source VARCHAR(64) NOT NULL,"
    "  idempotency_key VARCHAR(128) NOT NULL DEFAULT '',"
    "  trace_id VARCHAR(64) NOT NULL DEFAULT '',"
    "  created_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,"
    "  KEY idx_econ_player_ts (player_id, ts_unix_ms),"
    "  KEY idx_econ_source_ts (source, ts_unix_ms),"
    "  KEY idx_econ_idem (idempotency_key)"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4";

int64_t NowUnixMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string TruncateStr(const std::string &s, size_t max_len) {
    return s.size() <= max_len ? s : s.substr(0, max_len);
}

}  // namespace

EconomyLedger &EconomyLedger::Instance() {
    static EconomyLedger inst;
    return inst;
}

EconomyLedger::EconomyLedger() {
    if (const char *p = std::getenv("LUNASERVER_ECONOMY_LEDGER_FILE")) {
        ledger_file_path_ = p;
    }
}

bool EconomyLedger::EnsureTable() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (table_ready_)
            return true;
    }
    auto *pool = ConnectionPool::getconnectionPool();
    if (!pool || !pool->isInitialized())
        return false;
    auto conn = pool->getConnection();
    if (!conn)
        return false;
    if (!conn->update(kCreateEconomyLedgerSql))
        return false;
    std::lock_guard<std::mutex> lk(mu_);
    table_ready_ = true;
    return true;
}

std::string EconomyLedger::SerializeJson(const EconomyLedgerEntry &e) {
    Json::Value root;
    root["ts_unix_ms"] = static_cast<Json::Int64>(e.ts_unix_ms);
    root["player_id"] = static_cast<Json::UInt64>(e.player_id);
    root["asset_type"] = e.asset_type;
    root["asset_id"] = static_cast<Json::UInt>(e.asset_id);
    root["delta"] = static_cast<Json::Int64>(e.delta);
    root["balance_before"] = static_cast<Json::UInt64>(e.balance_before);
    root["balance_after"] = static_cast<Json::UInt64>(e.balance_after);
    root["asset_version"] = static_cast<Json::UInt64>(e.asset_version);
    root["source"] = e.source;
    root["idempotency_key"] = e.idempotency_key;
    root["trace_id"] = e.trace_id;
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    return Json::writeString(wb, root);
}

void EconomyLedger::RecordLocalInternal(EconomyLedgerEntry entry) {
    if (entry.ts_unix_ms == 0)
        entry.ts_unix_ms = NowUnixMs();
    if (entry.asset_type.empty())
        entry.asset_type = "ITEM";
    if (entry.trace_id.empty()) {
        const char *tid = GetLogTraceId();
        if (tid && tid[0] != '\0')
            entry.trace_id = tid;
    }

    const std::string line = SerializeJson(entry);
    LOG_INFO << "ECONOMY_LEDGER " << line;

    std::lock_guard<std::mutex> lk(mu_);
    ring_.push_back(std::move(entry));
    while (ring_.size() > kMaxRingEntries)
        ring_.pop_front();
    if (!ledger_file_path_.empty()) {
        std::ofstream out(ledger_file_path_, std::ios::out | std::ios::app);
        if (out)
            out << line << '\n';
    }
}

void EconomyLedger::RecordLocal(EconomyLedgerEntry entry) {
    RecordLocalInternal(std::move(entry));
}

bool EconomyLedger::InsertOnConnection(Connection *conn, EconomyLedgerEntry entry) {
    if (!conn || entry.player_id == 0 || entry.asset_id == 0)
        return false;
    if (entry.ts_unix_ms == 0)
        entry.ts_unix_ms = NowUnixMs();
    if (entry.asset_type.empty())
        entry.asset_type = "ITEM";
    if (entry.trace_id.empty()) {
        const char *tid = GetLogTraceId();
        if (tid && tid[0] != '\0')
            entry.trace_id = tid;
    }

    const std::vector<std::string> params = {
        std::to_string(entry.ts_unix_ms),
        std::to_string(entry.player_id),
        TruncateStr(entry.asset_type, 16),
        std::to_string(entry.asset_id),
        std::to_string(entry.delta),
        std::to_string(entry.balance_before),
        std::to_string(entry.balance_after),
        std::to_string(entry.asset_version),
        TruncateStr(entry.source, 64),
        TruncateStr(entry.idempotency_key, 128),
        TruncateStr(entry.trace_id, 64),
    };
    const bool ok = conn->UpdatePrepared(
        "INSERT INTO economy_ledger "
        "(ts_unix_ms, player_id, asset_type, asset_id, delta, balance_before, balance_after, "
        "asset_version, source, idempotency_key, trace_id) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
        params);
    if (!ok)
        return false;

    RecordLocalInternal(std::move(entry));
    return true;
}

std::vector<EconomyLedgerEntry> EconomyLedger::Recent(size_t limit) const {
    if (limit == 0)
        return {};
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<EconomyLedgerEntry> out;
    out.reserve(std::min(limit, ring_.size()));
    for (auto it = ring_.rbegin(); it != ring_.rend() && out.size() < limit; ++it) {
        out.push_back(*it);
    }
    return out;
}

std::vector<EconomyLedgerEntry> EconomyLedger::RecentForPlayer(uint64_t player_id,
                                                               size_t limit) const {
    if (limit == 0 || player_id == 0)
        return {};
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<EconomyLedgerEntry> out;
    for (auto it = ring_.rbegin(); it != ring_.rend() && out.size() < limit; ++it) {
        if (it->player_id == player_id)
            out.push_back(*it);
    }
    return out;
}

void EconomyLedger::SetLedgerFilePath(const std::string &path) {
    std::lock_guard<std::mutex> lk(mu_);
    ledger_file_path_ = path;
}

void EconomyLedger::ClearMemoryForTest() {
    std::lock_guard<std::mutex> lk(mu_);
    ring_.clear();
}
