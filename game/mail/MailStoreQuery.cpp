/**
 * @brief 邮件查询与行解析。普通读取自行获取连接，锁定读取沿用调用方事务。
 */

#include "MailStore.h"
#include "Connection.h"

#include <mysql/mysql.h>
#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace {

int64_t CellI64(MYSQL_ROW row, unsigned idx) {
    if (!row || !row[idx])
        return 0;
    return static_cast<int64_t>(std::strtoll(row[idx], nullptr, 10));
}

uint64_t CellU64(MYSQL_ROW row, unsigned idx) {
    if (!row || !row[idx])
        return 0;
    return static_cast<uint64_t>(std::strtoull(row[idx], nullptr, 10));
}

std::string CellStr(MYSQL_ROW row, unsigned idx) {
    if (!row || !row[idx])
        return "";
    return row[idx];
}

bool FillMailRow(MYSQL_ROW row, mail::MailInstanceRow *out) {
    if (!row || !out)
        return false;
    out->mail_id = CellU64(row, 0);
    out->owner_scope = CellStr(row, 1);
    out->receiver_id = CellU64(row, 2);
    out->sender_type = CellStr(row, 3);
    out->sender_id = CellU64(row, 4);
    out->source_system = CellStr(row, 5);
    out->business_key = CellStr(row, 6);
    out->template_id = CellStr(row, 7);
    out->template_version = static_cast<int>(CellI64(row, 8));
    out->category = CellStr(row, 9);
    out->priority = static_cast<int>(CellI64(row, 10));
    out->sender_name_snapshot = CellStr(row, 11);
    out->title_snapshot = CellStr(row, 12);
    out->body_snapshot = CellStr(row, 13);
    out->read_state = CellStr(row, 14);
    out->read_at = CellI64(row, 15);
    out->visible_state = CellStr(row, 16);
    out->has_attachment = CellI64(row, 17) != 0;
    out->attachment_state = CellStr(row, 18);
    out->is_favorite = CellI64(row, 19) != 0;
    out->sent_at = CellI64(row, 20);
    out->expire_at = CellI64(row, 21);
    out->deleted_at = CellI64(row, 22);
    out->row_version = CellI64(row, 23);
    out->created_at = CellI64(row, 24);
    out->updated_at = CellI64(row, 25);
    return out->mail_id > 0;
}

const char *kMailSelectCols =
    "mail_id,owner_scope,receiver_id,sender_type,sender_id,source_system,business_key,"
    "template_id,template_version,category,priority,sender_name_snapshot,title_snapshot,"
    "body_snapshot,read_state,read_at,visible_state,has_attachment,attachment_state,"
    "is_favorite,sent_at,expire_at,deleted_at,row_version,created_at,updated_at";

// 两种查询的列顺序一致。结果集只在这里释放一次，不接管连接。
bool ReadAttachmentRows(MYSQL_RES *res, std::vector<mail::MailAttachmentRow> *out) {
    if (!res)
        return false;
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(res))) {
        mail::MailAttachmentRow a;
        a.attachment_id = CellU64(row, 0);
        a.mail_id = CellU64(row, 1);
        a.slot_index = static_cast<int>(CellI64(row, 2));
        a.asset_type = CellStr(row, 3);
        a.asset_id = CellU64(row, 4);
        a.count = static_cast<uint32_t>(CellU64(row, 5));
        a.bind_type = CellStr(row, 6);
        a.payload = CellStr(row, 7);
        a.claim_state = CellStr(row, 8);
        a.asset_transaction_id = CellStr(row, 9);
        a.claimed_at = CellI64(row, 10);
        out->push_back(a);
    }
    mysql_free_result(res);
    return true;
}

}  // namespace

bool MailStore::CountActiveMails(uint64_t receiver_id, int *count) {
    if (!count || !EnsureTables())
        return false;
    auto conn = GetConnection();
    if (!conn)
        return false;
    std::ostringstream sql;
    sql << "SELECT COUNT(*) FROM mail_instance WHERE receiver_id=" << receiver_id
        << " AND visible_state='ACTIVE'";
    MYSQL_RES *res = conn->query(sql.str());
    if (!res)
        return false;
    MYSQL_ROW row = mysql_fetch_row(res);
    *count = row && row[0] ? std::atoi(row[0]) : 0;
    mysql_free_result(res);
    return true;
}

bool MailStore::CountFavorites(uint64_t receiver_id, int *count) {
    if (!count || !EnsureTables())
        return false;
    auto conn = GetConnection();
    if (!conn)
        return false;
    std::ostringstream sql;
    sql << "SELECT COUNT(*) FROM mail_instance WHERE receiver_id=" << receiver_id
        << " AND visible_state='ACTIVE' AND is_favorite=1";
    MYSQL_RES *res = conn->query(sql.str());
    if (!res)
        return false;
    MYSQL_ROW row = mysql_fetch_row(res);
    *count = row && row[0] ? std::atoi(row[0]) : 0;
    mysql_free_result(res);
    return true;
}

MailLookup MailStore::LookupMail(uint64_t mail_id, mail::MailInstanceRow *out) {
    if (!out || !EnsureTables())
        return MailLookup::kError;
    auto conn = GetConnection();
    if (!conn)
        return MailLookup::kError;
    std::ostringstream sql;
    sql << "SELECT " << kMailSelectCols << " FROM mail_instance WHERE mail_id=" << mail_id
        << " LIMIT 1";
    MYSQL_RES *res = conn->query(sql.str());
    if (!res)
        return MailLookup::kError;
    MYSQL_ROW row = mysql_fetch_row(res);
    if (!row) {
        mysql_free_result(res);
        return MailLookup::kMiss;
    }
    const bool ok = FillMailRow(row, out);
    mysql_free_result(res);
    return ok ? MailLookup::kHit : MailLookup::kError;
}

bool MailStore::LoadMail(uint64_t mail_id, mail::MailInstanceRow *out) {
    return LookupMail(mail_id, out) == MailLookup::kHit;
}

MailLookup MailStore::LookupMailForUpdate(Connection *conn, uint64_t mail_id,
                                          mail::MailInstanceRow *out) {
    if (!conn || !out)
        return MailLookup::kError;
    std::ostringstream sql;
    sql << "SELECT " << kMailSelectCols << " FROM mail_instance WHERE mail_id=" << mail_id
        << " LIMIT 1 FOR UPDATE";
    MYSQL_RES *res = conn->query(sql.str());
    if (!res)
        return MailLookup::kError;
    MYSQL_ROW row = mysql_fetch_row(res);
    if (!row) {
        mysql_free_result(res);
        return MailLookup::kMiss;
    }
    const bool ok = FillMailRow(row, out);
    mysql_free_result(res);
    return ok ? MailLookup::kHit : MailLookup::kError;
}

bool MailStore::LoadMailForUpdate(Connection *conn, uint64_t mail_id, mail::MailInstanceRow *out) {
    return LookupMailForUpdate(conn, mail_id, out) == MailLookup::kHit;
}

bool MailStore::CountFavoritesForUpdate(Connection *conn, uint64_t receiver_id, int *count) {
    if (!conn || !count)
        return false;
    std::ostringstream sql;
    sql << "SELECT mail_id FROM mail_instance WHERE receiver_id=" << receiver_id
        << " AND visible_state='ACTIVE' AND is_favorite=1 FOR UPDATE";
    MYSQL_RES *res = conn->query(sql.str());
    if (!res)
        return false;
    int n = 0;
    while (mysql_fetch_row(res))
        ++n;
    mysql_free_result(res);
    *count = n;
    return true;
}

bool MailStore::LoadAttachments(uint64_t mail_id, std::vector<mail::MailAttachmentRow> *out) {
    if (!out || !EnsureTables())
        return false;
    out->clear();
    auto conn = GetConnection();
    if (!conn)
        return false;
    std::ostringstream sql;
    sql << "SELECT attachment_id,mail_id,slot_index,asset_type,asset_id,count,bind_type,payload,"
        << "claim_state,asset_transaction_id,claimed_at FROM mail_attachment WHERE mail_id="
        << mail_id << " ORDER BY slot_index ASC";
    MYSQL_RES *res = conn->query(sql.str());
    return ReadAttachmentRows(res, out);
}

bool MailStore::LoadAttachmentsForUpdate(Connection *conn, uint64_t mail_id,
                                         std::vector<mail::MailAttachmentRow> *out) {
    if (!conn || !out)
        return false;
    out->clear();
    std::ostringstream sql;
    sql << "SELECT attachment_id,mail_id,slot_index,asset_type,asset_id,count,bind_type,payload,"
        << "claim_state,asset_transaction_id,claimed_at FROM mail_attachment WHERE mail_id="
        << mail_id << " ORDER BY slot_index ASC FOR UPDATE";
    MYSQL_RES *res = conn->query(sql.str());
    return ReadAttachmentRows(res, out);
}

MailLookup MailStore::FindByBusinessKey(const std::string &source_system,
                                        const std::string &business_key, uint64_t receiver_id,
                                        mail::MailInstanceRow *out) {
    if (!out || !EnsureTables())
        return MailLookup::kError;
    auto conn = GetConnection();
    if (!conn)
        return MailLookup::kError;
    std::ostringstream sql;
    sql << "SELECT " << kMailSelectCols << " FROM mail_instance WHERE source_system='"
        << conn->EscapeSql(source_system) << "' AND business_key='" << conn->EscapeSql(business_key)
        << "' AND receiver_id=" << receiver_id << " LIMIT 1";
    MYSQL_RES *res = conn->query(sql.str());
    if (!res)
        return MailLookup::kError;
    MYSQL_ROW row = mysql_fetch_row(res);
    if (!row) {
        mysql_free_result(res);
        return MailLookup::kMiss;
    }
    const bool ok = FillMailRow(row, out);
    mysql_free_result(res);
    return ok ? MailLookup::kHit : MailLookup::kError;
}

MailLookup MailStore::FindOriginalClaimReceipt(uint64_t mail_id, uint64_t actor_id,
                                               MailClaimReceiptData *out) {
    if (!out || !EnsureTables())
        return MailLookup::kError;
    *out = MailClaimReceiptData{};
    auto conn = GetConnection();
    if (!conn)
        return MailLookup::kError;
    std::ostringstream sql;
    sql << "SELECT after_state FROM mail_operation_log WHERE mail_id=" << mail_id
        << " AND actor_id=" << actor_id
        << " AND operation_type='CLAIM' AND result_code='OK' ORDER BY operation_id ASC LIMIT 1";
    MYSQL_RES *res = conn->query(sql.str());
    if (!res)
        return MailLookup::kError;
    MYSQL_ROW row = mysql_fetch_row(res);
    if (!row) {
        mysql_free_result(res);
        return MailLookup::kMiss;
    }
    const std::string after = CellStr(row, 0);
    mysql_free_result(res);
    if (!ParseClaimAfterState(after, out)) {
        *out = MailClaimReceiptData{};
        return MailLookup::kHit;
    }
    return MailLookup::kHit;
}

MailLookup MailStore::FindOpByIdempotency(const std::string &key, MailOpLogRow *out) {
    if (!out || !EnsureTables())
        return MailLookup::kError;
    auto conn = GetConnection();
    if (!conn)
        return MailLookup::kError;
    std::ostringstream sql;
    sql << "SELECT operation_id,mail_id,actor_id,operation_type,idempotency_key,before_state,"
        << "after_state,result_code,trace_id,created_at FROM mail_operation_log WHERE "
           "idempotency_key='"
        << conn->EscapeSql(key) << "' LIMIT 1";
    MYSQL_RES *res = conn->query(sql.str());
    if (!res)
        return MailLookup::kError;
    MYSQL_ROW row = mysql_fetch_row(res);
    if (!row) {
        mysql_free_result(res);
        return MailLookup::kMiss;
    }
    out->operation_id = CellU64(row, 0);
    out->mail_id = CellU64(row, 1);
    out->actor_id = CellU64(row, 2);
    out->operation_type = CellStr(row, 3);
    out->idempotency_key = CellStr(row, 4);
    out->before_state = CellStr(row, 5);
    out->after_state = CellStr(row, 6);
    out->result_code = CellStr(row, 7);
    out->trace_id = CellStr(row, 8);
    out->created_at = CellI64(row, 9);
    mysql_free_result(res);
    return MailLookup::kHit;
}

bool MailStore::Summarize(uint64_t receiver_id, int64_t now_utc, int64_t /*mailbox_version*/,
                          int *unread_system, int *unread_activity, int *unread_social,
                          int *unread_trade, int *unclaimed_attach, int *expiring_soon,
                          int *current_count) {
    if (!EnsureTables())
        return false;
    auto conn = GetConnection();
    if (!conn)
        return false;
    *unread_system = *unread_activity = *unread_social = *unread_trade = 0;
    *unclaimed_attach = *expiring_soon = *current_count = 0;

    {
        std::ostringstream sql;
        sql << "SELECT category, COUNT(*) FROM mail_instance WHERE receiver_id=" << receiver_id
            << " AND visible_state='ACTIVE' AND read_state='UNREAD' GROUP BY category";
        MYSQL_RES *res = conn->query(sql.str());
        if (!res)
            return false;
        MYSQL_ROW row;
        while ((row = mysql_fetch_row(res))) {
            const std::string cat = CellStr(row, 0);
            const int n = row[1] ? std::atoi(row[1]) : 0;
            if (cat == "ACTIVITY")
                *unread_activity = n;
            else if (cat == "SOCIAL")
                *unread_social = n;
            else if (cat == "TRADE")
                *unread_trade = n;
            else
                *unread_system = n;
        }
        mysql_free_result(res);
    }
    {
        std::ostringstream sql;
        sql << "SELECT COUNT(*) FROM mail_instance WHERE receiver_id=" << receiver_id
            << " AND visible_state='ACTIVE' AND attachment_state='UNCLAIMED'";
        MYSQL_RES *res = conn->query(sql.str());
        if (!res)
            return false;
        MYSQL_ROW row = mysql_fetch_row(res);
        *unclaimed_attach = row && row[0] ? std::atoi(row[0]) : 0;
        mysql_free_result(res);
    }
    {
        const int64_t soon = now_utc + 72 * 3600;
        std::ostringstream sql;
        sql << "SELECT COUNT(*) FROM mail_instance WHERE receiver_id=" << receiver_id
            << " AND visible_state='ACTIVE' AND expire_at>" << now_utc
            << " AND expire_at<=" << soon;
        MYSQL_RES *res = conn->query(sql.str());
        if (!res)
            return false;
        MYSQL_ROW row = mysql_fetch_row(res);
        *expiring_soon = row && row[0] ? std::atoi(row[0]) : 0;
        mysql_free_result(res);
    }
    return CountActiveMails(receiver_id, current_count);
}

namespace {

bool DecodeCursor(const std::string &cursor, int *priority, int *unclaimed, int *unread,
                  int64_t *sent_at, uint64_t *mail_id) {
    if (cursor.empty())
        return false;
    // format: p|u|r|s|id
    int p = 0, u = 0, r = 0;
    long long s = 0;
    unsigned long long id = 0;
    if (std::sscanf(cursor.c_str(), "%d|%d|%d|%lld|%llu", &p, &u, &r, &s, &id) != 5)
        return false;
    *priority = p;
    *unclaimed = u;
    *unread = r;
    *sent_at = static_cast<int64_t>(s);
    *mail_id = static_cast<uint64_t>(id);
    return true;
}

std::string EncodeCursor(int priority, int unclaimed, int unread, int64_t sent_at,
                         uint64_t mail_id) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%d|%d|%d|%lld|%llu", priority, unclaimed, unread,
                  static_cast<long long>(sent_at), static_cast<unsigned long long>(mail_id));
    return buf;
}

}  // namespace

bool MailStore::ListMails(uint64_t receiver_id, const MailListFilter &filter,
                          std::vector<MailListItem> *out, std::string *next_cursor) {
    if (!out || !next_cursor || !EnsureTables())
        return false;
    out->clear();
    *next_cursor = "";
    auto conn = GetConnection();
    if (!conn)
        return false;

    int limit = filter.limit > 0 ? filter.limit : 20;
    if (limit > 100)
        limit = 100;

    std::ostringstream sql;
    sql << "SELECT " << kMailSelectCols << " FROM mail_instance WHERE receiver_id=" << receiver_id
        << " AND visible_state='ACTIVE'";
    if (!filter.category.empty())
        sql << " AND category='" << conn->EscapeSql(filter.category) << "'";
    if (filter.only_unread)
        sql << " AND read_state='UNREAD'";
    if (filter.only_has_attachment)
        sql << " AND has_attachment=1";
    if (filter.only_unclaimed)
        sql << " AND attachment_state='UNCLAIMED'";
    if (filter.only_favorite)
        sql << " AND is_favorite=1";
    if (filter.only_expiring_soon) {
        // 调用方应传入 now；此处用 UNIX_TIMESTAMP 近似
        sql << " AND expire_at>UNIX_TIMESTAMP() AND expire_at<=UNIX_TIMESTAMP()+259200";
    }
    if (!filter.keyword.empty())
        sql << " AND (title_snapshot LIKE '%" << conn->EscapeSql(filter.keyword)
            << "%' OR body_snapshot LIKE '%" << conn->EscapeSql(filter.keyword) << "%')";

    int cp = 0, cu = 0, cr = 0;
    int64_t cs = 0;
    uint64_t cid = 0;
    if (DecodeCursor(filter.cursor, &cp, &cu, &cr, &cs, &cid)) {
        // priority DESC, unclaimed DESC, unread DESC, sent_at DESC, mail_id DESC
        sql << " AND (priority < " << cp << " OR (priority=" << cp << " AND "
            << "(CASE WHEN attachment_state='UNCLAIMED' THEN 1 ELSE 0 END) < " << cu
            << ") OR (priority=" << cp
            << " AND (CASE WHEN attachment_state='UNCLAIMED' THEN 1 ELSE 0 END)=" << cu
            << " AND (CASE WHEN read_state='UNREAD' THEN 1 ELSE 0 END) < " << cr
            << ") OR (priority=" << cp
            << " AND (CASE WHEN attachment_state='UNCLAIMED' THEN 1 ELSE 0 END)=" << cu
            << " AND (CASE WHEN read_state='UNREAD' THEN 1 ELSE 0 END)=" << cr << " AND (sent_at < "
            << cs << " OR (sent_at=" << cs << " AND mail_id < " << cid << "))))";
    }

    sql << " ORDER BY priority DESC, "
        << "(CASE WHEN attachment_state='UNCLAIMED' THEN 1 ELSE 0 END) DESC, "
        << "(CASE WHEN read_state='UNREAD' THEN 1 ELSE 0 END) DESC, "
        << "sent_at DESC, mail_id DESC LIMIT " << (limit + 1);

    MYSQL_RES *res = conn->query(sql.str());
    if (!res)
        return false;
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(res))) {
        MailListItem item;
        if (!FillMailRow(row, &item.row))
            continue;
        out->push_back(item);
    }
    mysql_free_result(res);

    if (static_cast<int>(out->size()) > limit) {
        out->pop_back();
        const auto &last = out->back().row;
        const int u = last.attachment_state == "UNCLAIMED" ? 1 : 0;
        const int r = last.read_state == "UNREAD" ? 1 : 0;
        *next_cursor = EncodeCursor(last.priority, u, r, last.sent_at, last.mail_id);
    }
    return true;
}

bool MailStore::SelectAutoCleanupCandidates(uint64_t receiver_id, int64_t now_utc,
                                            int protect_hours, int limit,
                                            std::vector<uint64_t> *mail_ids) {
    if (!mail_ids || !EnsureTables())
        return false;
    mail_ids->clear();
    auto conn = GetConnection();
    if (!conn)
        return false;
    const int64_t protect_before = now_utc - static_cast<int64_t>(protect_hours) * 3600;
    // 顺序：已读无附件 > 附件已领取 > 已读活动 > 其他可清理
    std::ostringstream sql;
    sql << "SELECT mail_id FROM mail_instance WHERE receiver_id=" << receiver_id
        << " AND visible_state='ACTIVE' AND is_favorite=0"
        << " AND attachment_state NOT IN ('UNCLAIMED','CLAIMING')"
        << " AND sent_at<=" << protect_before << " ORDER BY "
        << "CASE "
        << "WHEN read_state='READ' AND has_attachment=0 THEN 0 "
        << "WHEN attachment_state='CLAIMED' THEN 1 "
        << "WHEN read_state='READ' AND category='ACTIVITY' THEN 2 "
        << "ELSE 3 END ASC, sent_at ASC LIMIT " << limit;
    MYSQL_RES *res = conn->query(sql.str());
    if (!res)
        return false;
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(res))) {
        if (row[0])
            mail_ids->push_back(static_cast<uint64_t>(std::strtoull(row[0], nullptr, 10)));
    }
    mysql_free_result(res);
    return true;
}
