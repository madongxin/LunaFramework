/**
 * @file GmAuditLog.cpp
 * @brief GM 与管理操作审计流水实现（内存环 + JSONL + 可选 MySQL 预处理落库）
 */

#include "GmAuditLog.h"

#ifdef WEBSERVER_ENABLE_MYSQL
#include "Connection.h"
#include "ConnectionPool.h"
#endif
#include "Logging.h"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <json/json.h>

namespace {

constexpr const char *kCreateGmAuditLogSql =
    "CREATE TABLE IF NOT EXISTS gm_audit_log ("
    "  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY,"
    "  ts_unix_ms BIGINT NOT NULL,"
    "  actor VARCHAR(64) NOT NULL,"
    "  source_ip VARCHAR(64) NOT NULL DEFAULT '',"
    "  action VARCHAR(64) NOT NULL,"
    "  target VARCHAR(128) NOT NULL DEFAULT '',"
    "  detail_json TEXT NOT NULL,"
    "  ok TINYINT(1) NOT NULL DEFAULT 1,"
    "  error_code VARCHAR(64) NOT NULL DEFAULT '',"
    "  trace_id VARCHAR(64) NOT NULL DEFAULT '',"
    "  created_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,"
    "  KEY idx_gm_audit_ts (ts_unix_ms),"
    "  KEY idx_gm_audit_action_ts (action, ts_unix_ms),"
    "  KEY idx_gm_audit_actor (actor)"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4";

int64_t NowUnixMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string TruncateStr(const std::string &s, size_t max_len) {
    return s.size() <= max_len ? s : s.substr(0, max_len);
}

}  // namespace

GmAuditLog &GmAuditLog::Instance() {
    static GmAuditLog inst;
    return inst;
}

GmAuditLog::GmAuditLog() {
    const char *env_path = std::getenv("LUNASERVER_GM_AUDIT_FILE");
    if (env_path) {
        audit_file_path_ = env_path;
    } else {
        audit_file_path_ = "./log/gm_audit.jsonl";
    }
}

bool GmAuditLog::EnsureTable() {
#ifdef WEBSERVER_ENABLE_MYSQL
    auto *pool = ConnectionPool::getconnectionPool();
    if (!pool || !pool->isInitialized())
        return false;
    auto conn = pool->getConnection();
    if (!conn)
        return false;
    if (!conn->update(kCreateGmAuditLogSql))
        return false;
    std::lock_guard<std::mutex> lk(mu_);
    mysql_persist_enabled_ = true;
    return true;
#else
    return false;
#endif
}

void GmAuditLog::SetMysqlPersistEnabled(bool enabled) {
    std::lock_guard<std::mutex> lk(mu_);
    mysql_persist_enabled_ = enabled;
}

std::string GmAuditLog::SerializeEntryJson(const GmAuditEntry &e) {
    Json::Value root;
    root["ts_unix_ms"] = static_cast<Json::Int64>(e.ts_unix_ms);
    root["actor"] = e.actor;
    root["source_ip"] = e.source_ip;
    root["action"] = e.action;
    root["target"] = e.target;
    root["detail_json"] = e.detail_json;
    root["ok"] = e.ok;
    root["error_code"] = e.error_code;
    root["trace_id"] = e.trace_id;
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    return Json::writeString(wb, root);
}

void GmAuditLog::AppendToFileLocked(const std::string &json_line) const {
    if (audit_file_path_.empty())
        return;
    std::ofstream out(audit_file_path_, std::ios::out | std::ios::app);
    if (!out)
        return;
    out << json_line << '\n';
}

void GmAuditLog::TryPersistMysql(const GmAuditEntry &e) const {
#ifdef WEBSERVER_ENABLE_MYSQL
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!mysql_persist_enabled_)
            return;
    }
    auto *pool = ConnectionPool::getconnectionPool();
    if (!pool || !pool->isInitialized())
        return;
    auto conn = pool->getConnection();
    if (!conn)
        return;
    const std::vector<std::string> params = {
        std::to_string(e.ts_unix_ms),
        TruncateStr(e.actor, 64),
        TruncateStr(e.source_ip, 64),
        TruncateStr(e.action, 64),
        TruncateStr(e.target, 128),
        TruncateStr(e.detail_json, 4096),
        e.ok ? "1" : "0",
        TruncateStr(e.error_code, 64),
        TruncateStr(e.trace_id, 64),
    };
    (void)conn->UpdatePrepared(
        "INSERT INTO gm_audit_log "
        "(ts_unix_ms, actor, source_ip, action, target, detail_json, ok, error_code, trace_id) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)",
        params);
#else
    (void)e;
#endif
}

void GmAuditLog::Record(GmAuditEntry entry) {
    if (entry.ts_unix_ms == 0)
        entry.ts_unix_ms = NowUnixMs();
    if (entry.actor.empty())
        entry.actor = "unknown";
    if (entry.detail_json.empty())
        entry.detail_json = "{}";

    const std::string line = SerializeEntryJson(entry);
    LOG_INFO << "GM_AUDIT " << line;

    {
        std::lock_guard<std::mutex> lk(mu_);
        ring_.push_back(entry);
        while (ring_.size() > kMaxRingEntries)
            ring_.pop_front();
        AppendToFileLocked(line);
    }

    TryPersistMysql(entry);
}

std::vector<GmAuditEntry> GmAuditLog::Recent(size_t limit) const {
    if (limit == 0)
        return {};
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<GmAuditEntry> out;
    out.reserve(std::min(limit, ring_.size()));
    for (auto it = ring_.rbegin(); it != ring_.rend() && out.size() < limit; ++it) {
        out.push_back(*it);
    }
    return out;
}

void GmAuditLog::SetAuditFilePath(const std::string &path) {
    std::lock_guard<std::mutex> lk(mu_);
    audit_file_path_ = path;
}

void GmAuditLog::ClearMemoryForTest() {
    std::lock_guard<std::mutex> lk(mu_);
    ring_.clear();
}
