#pragma once

/**
 * @file GmAuditLog.h
 * @brief GM 与管理后台写操作不可篡改审计流水
 *
 * 采用三层落盘策略以兼容全部 5 类进程角色（含 Formal 下禁止直连 MySQL 的 gateway）：
 *   1. 进程内环形缓冲（最近 512 条，供 GET /api/gm/audit 即时查询）
 *   2. 结构化 LOG_INFO + 本地 JSONL 审计文件（LUNASERVER_GM_AUDIT_FILE，默认 ./log/gm_audit.jsonl）
 *   3. 当 MySQL 连接池已初始化（如 gamedb/all）时，经预处理语句写入 gm_audit_log 表
 */

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

struct GmAuditEntry {
    int64_t ts_unix_ms = 0;
    std::string actor;
    std::string source_ip;
    std::string action;
    std::string target;
    std::string detail_json;
    bool ok = true;
    std::string error_code;
    std::string trace_id;
};

class GmAuditLog {
public:
    static GmAuditLog &Instance();

    /** 若 MySQL 连接池已初始化则确保 gm_audit_log 表存在，并启用 MySQL 审计落库。 */
    bool EnsureTable();

    /** 显式开关 MySQL 审计落库（默认关闭，调用 EnsureTable 成功时自动开启，避免误触发懒建池）。 */
    void SetMysqlPersistEnabled(bool enabled);

    /** 记录一条审计事件（自动填充时间戳，写内存缓冲 + 日志/JSONL + 可选 MySQL）。 */
    void Record(GmAuditEntry entry);

    /** 查询最近 limit 条审计记录（按时间倒序，最新在前）。 */
    std::vector<GmAuditEntry> Recent(size_t limit = 50) const;

    /** 覆盖审计 JSONL 文件路径（传空则禁用文件写入；供测试或自定义路径使用）。 */
    void SetAuditFilePath(const std::string &path);

    /** 清空内存环形缓冲（仅单元测试使用）。 */
    void ClearMemoryForTest();

private:
    GmAuditLog();
    static std::string SerializeEntryJson(const GmAuditEntry &e);
    void AppendToFileLocked(const std::string &json_line) const;
    void TryPersistMysql(const GmAuditEntry &e) const;

    static constexpr size_t kMaxRingEntries = 512;

    mutable std::mutex mu_;
    bool mysql_persist_enabled_ = false;
    std::string audit_file_path_;
    std::deque<GmAuditEntry> ring_;
};
