#pragma once

/**
 * @file EconomyLedger.h
 * @brief 只追加的经济产消审计账本（MySQL 同事务写 + 内存环 + 结构化日志/可选 JSONL）
 *
 * 所有道具/货币的 GRANT / CONSUME / MAIL_CLAIM 变动均记录变更前后余额、增量、来源、
 * 幂等键与全链路 trace_id，支撑防刷金风控、财务对账与客诉回溯。
 */

#include "Connection.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

struct EconomyLedgerEntry {
    int64_t ts_unix_ms = 0;
    uint64_t player_id = 0;
    std::string asset_type = "ITEM";
    uint32_t asset_id = 0;
    int64_t delta = 0;
    uint64_t balance_before = 0;
    uint64_t balance_after = 0;
    uint64_t asset_version = 0;
    std::string source;
    std::string idempotency_key;
    std::string trace_id;
};

class EconomyLedger {
public:
    static EconomyLedger &Instance();

    /** 确保 economy_ledger 表存在（仅 MySQL 池已初始化时执行）。 */
    bool EnsureTable();

    /**
     * 在调用方已开启的 MySQL 事务连接上插入一条产消流水（与资产更新原子提交）。
     * 同时记录到进程内环形缓冲与结构化日志（可选追加 JSONL）。
     */
    bool InsertOnConnection(Connection *conn, EconomyLedgerEntry entry);

    /** 仅记录内存环 + 结构化日志/JSONL（不触碰 MySQL，供非 DB 进程或离线单测使用）。 */
    void RecordLocal(EconomyLedgerEntry entry);

    /** 查询最近 limit 条流水（最新在前）。 */
    std::vector<EconomyLedgerEntry> Recent(size_t limit = 50) const;

    /** 按 player_id 过滤查询最近 limit 条流水（最新在前）。 */
    std::vector<EconomyLedgerEntry> RecentForPlayer(uint64_t player_id, size_t limit = 50) const;

    /** 设置 JSONL 文件路径（空字符串禁用文件落盘）。 */
    void SetLedgerFilePath(const std::string &path);

    /** 供单元测试清空内存缓冲。 */
    void ClearMemoryForTest();

private:
    EconomyLedger();
    static std::string SerializeJson(const EconomyLedgerEntry &e);
    void RecordLocalInternal(EconomyLedgerEntry entry);

    static constexpr size_t kMaxRingEntries = 1024;

    mutable std::mutex mu_;
    bool table_ready_ = false;
    std::string ledger_file_path_;
    std::deque<EconomyLedgerEntry> ring_;
};
