#pragma once

/**
 * @file MailStore.h
 * @brief 邮件表 MySQL 访问（raw SQL，与 PlayerItemStore 风格一致）
 *
 * 投递/领取在同一 Connection 事务内完成；幂等靠 business_key 与 op_log。
 * Lookup 区分 kMiss/kHit/kError——查询失败不得当成未命中后继续执行。
 */

#include "MailTypes.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class Connection;

struct MailListFilter {
    std::string category;  // 空=全部
    bool only_unread = false;
    bool only_has_attachment = false;
    bool only_unclaimed = false;
    bool only_expiring_soon = false;  // 72h 内
    bool only_favorite = false;
    std::string keyword;
    std::string cursor;
    int limit = 20;
};

struct MailListItem {
    mail::MailInstanceRow row;
};

enum class MailLookup { kMiss, kHit, kError };

struct MailReceiptGrant {
    uint64_t asset_id = 0;
    uint32_t count = 0;
};

/** 首次 CLAIM 成功日志里的原始回执。缺字段时 verifiable 为 false，不补当前资产版本。 */
struct MailClaimReceiptData {
    bool verifiable = false;
    std::string claim_tx_id;
    uint64_t asset_version_at_claim = 0;
    std::vector<MailReceiptGrant> grants;
};

struct MailOpLogRow {
    uint64_t operation_id = 0;
    uint64_t mail_id = 0;
    uint64_t actor_id = 0;
    std::string operation_type;
    std::string idempotency_key;
    std::string before_state;
    std::string after_state;
    std::string result_code;
    std::string trace_id;
    int64_t created_at = 0;
};

/** 调用方实际用到的方法。默认对象仍由 Instance 返回。 */
class IMailStore {
public:
    virtual ~IMailStore() = default;
    virtual bool EnsureTables() = 0;
    virtual bool Begin(Connection *conn) = 0;
    virtual bool Commit(Connection *conn) = 0;
    virtual bool Rollback(Connection *conn) = 0;
    virtual bool InsertMail(Connection *conn, const mail::MailInstanceRow &row, uint64_t *mail_id,
                            bool *duplicate) = 0;
    virtual bool InsertAttachment(Connection *conn, const mail::MailAttachmentRow &row) = 0;
    virtual bool CountActiveMails(uint64_t receiver_id, int *count) = 0;
    virtual bool LoadMail(uint64_t mail_id, mail::MailInstanceRow *out) = 0;
    virtual MailLookup LookupMail(uint64_t mail_id, mail::MailInstanceRow *out) = 0;
    virtual MailLookup LookupMailForUpdate(Connection *conn, uint64_t mail_id,
                                           mail::MailInstanceRow *out) = 0;
    virtual bool CountFavoritesForUpdate(Connection *conn, uint64_t receiver_id, int *count) = 0;
    virtual bool LoadAttachments(uint64_t mail_id, std::vector<mail::MailAttachmentRow> *out) = 0;
    virtual bool LoadAttachmentsForUpdate(Connection *conn, uint64_t mail_id,
                                          std::vector<mail::MailAttachmentRow> *out) = 0;
    virtual bool UpdateMailRow(Connection *conn, const mail::MailInstanceRow &row) = 0;
    virtual bool UpdateAttachmentsClaimed(Connection *conn, uint64_t mail_id,
                                          const std::string &asset_tx_id, int64_t claimed_at) = 0;
    virtual bool UpdateAttachmentsClaimState(Connection *conn, uint64_t mail_id,
                                             const std::string &claim_state) = 0;
    virtual bool ListMails(uint64_t receiver_id, const MailListFilter &filter,
                           std::vector<MailListItem> *out, std::string *next_cursor) = 0;
    virtual bool Summarize(uint64_t receiver_id, int64_t now_utc, int64_t mailbox_version,
                           int *unread_system, int *unread_activity, int *unread_social,
                           int *unread_trade, int *unclaimed_attach, int *expiring_soon,
                           int *current_count) = 0;
    virtual MailLookup FindOpByIdempotency(const std::string &key, MailOpLogRow *out) = 0;
    virtual std::string FormatClaimAfterState(const std::string &claim_tx_id, int64_t row_version,
                                              uint64_t asset_version,
                                              const std::vector<MailReceiptGrant> &grants) const = 0;
    virtual bool ParseClaimAfterState(const std::string &after, MailClaimReceiptData *out) const = 0;
    virtual MailLookup FindOriginalClaimReceipt(uint64_t mail_id, uint64_t actor_id,
                                                MailClaimReceiptData *out) = 0;
    virtual bool InsertOpLog(Connection *conn, const MailOpLogRow &row) = 0;
    virtual bool SelectAutoCleanupCandidates(uint64_t receiver_id, int64_t now_utc, int protect_hours,
                                             int limit, std::vector<uint64_t> *mail_ids) = 0;
    virtual bool MarkExpiredBatch(int64_t now_utc, int limit, int *affected) = 0;
    virtual MailLookup FindByBusinessKey(const std::string &source_system,
                                         const std::string &business_key, uint64_t receiver_id,
                                         mail::MailInstanceRow *out) = 0;
    virtual std::shared_ptr<Connection> GetConnection() = 0;
};

class MailStore final : public IMailStore {
public:
    static MailStore &Instance();

    /** 建表/迁移检查；失败则 Available 语义上不可用。 */
    bool EnsureTables() override;
    bool Available() const { return available_; }

    bool Begin(Connection *conn) override;
    bool Commit(Connection *conn) override;
    bool Rollback(Connection *conn) override;

    /** 投递插入；冲突时返回 false 且 *duplicate=true（幂等命中）。 */
    bool InsertMail(Connection *conn, const mail::MailInstanceRow &row, uint64_t *mail_id,
                    bool *duplicate) override;
    bool InsertAttachment(Connection *conn, const mail::MailAttachmentRow &row) override;

    bool CountActiveMails(uint64_t receiver_id, int *count) override;
    bool CountFavorites(uint64_t receiver_id, int *count);

    bool LoadMail(uint64_t mail_id, mail::MailInstanceRow *out) override;
    MailLookup LookupMail(uint64_t mail_id, mail::MailInstanceRow *out) override;
    bool LoadMailForUpdate(Connection *conn, uint64_t mail_id, mail::MailInstanceRow *out);
    MailLookup LookupMailForUpdate(Connection *conn, uint64_t mail_id, mail::MailInstanceRow *out) override;
    bool CountFavoritesForUpdate(Connection *conn, uint64_t receiver_id, int *count) override;
    bool LoadAttachments(uint64_t mail_id, std::vector<mail::MailAttachmentRow> *out) override;
    bool LoadAttachmentsForUpdate(Connection *conn, uint64_t mail_id,
                                  std::vector<mail::MailAttachmentRow> *out) override;

    bool UpdateMailRow(Connection *conn, const mail::MailInstanceRow &row) override;
    bool UpdateAttachmentsClaimed(Connection *conn, uint64_t mail_id,
                                  const std::string &asset_tx_id, int64_t claimed_at) override;
    bool UpdateAttachmentsClaimState(Connection *conn, uint64_t mail_id,
                                     const std::string &claim_state) override;

    bool ListMails(uint64_t receiver_id, const MailListFilter &filter,
                   std::vector<MailListItem> *out, std::string *next_cursor) override;
    bool Summarize(uint64_t receiver_id, int64_t now_utc, int64_t mailbox_version,
                   int *unread_system, int *unread_activity, int *unread_social, int *unread_trade,
                   int *unclaimed_attach, int *expiring_soon, int *current_count) override;

    /** 查询失败是 kError，不能当成未命中后继续执行。 */
    MailLookup FindOpByIdempotency(const std::string &key, MailOpLogRow *out) override;
    std::string FormatClaimAfterState(const std::string &claim_tx_id, int64_t row_version,
                                      uint64_t asset_version,
                                      const std::vector<MailReceiptGrant> &grants) const override;
    bool ParseClaimAfterState(const std::string &after, MailClaimReceiptData *out) const override;
    /** 同一封邮件最早一条 result_code=OK 的 CLAIM。后来的 ALREADY_CLAIMED 不能代替它。 */
    MailLookup FindOriginalClaimReceipt(uint64_t mail_id, uint64_t actor_id,
                                        MailClaimReceiptData *out) override;
    bool InsertOpLog(Connection *conn, const MailOpLogRow &row) override;

    /** 自动清理候选：按规则排序的 mail_id 列表（保护期内收藏等跳过）。 */
    bool SelectAutoCleanupCandidates(uint64_t receiver_id, int64_t now_utc, int protect_hours,
                                     int limit, std::vector<uint64_t> *mail_ids) override;

    /** 批量把到期 ACTIVE 标为 EXPIRED；*affected 为本批行数。 */
    bool MarkExpiredBatch(int64_t now_utc, int limit, int *affected) override;

    /** 按幂等键查已存在投递（source_system+business_key+receiver）。 */
    MailLookup FindByBusinessKey(const std::string &source_system, const std::string &business_key,
                                 uint64_t receiver_id, mail::MailInstanceRow *out) override;

    std::shared_ptr<Connection> GetConnection() override;

private:
    MailStore() = default;
    bool available_ = false;
    bool tables_ready_ = false;
};
