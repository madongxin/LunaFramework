/**
 * @brief 邮件表初始化、事务控制与写入。所有事务写入仍使用调用方传入的连接。
 */

#include "MailStore.h"
#include "Connection.h"
#include "ConnectionPool.h"
#include "Logging.h"

#include <mysql/mysql.h>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <sstream>

namespace {

std::mutex g_mu;

}  // namespace

MailStore &MailStore::Instance() {
    static MailStore g;
    return g;
}

std::shared_ptr<Connection> MailStore::GetConnection() {
    if (!ConnectionPool::getconnectionPool()->isInitialized())
        return nullptr;
    return ConnectionPool::getconnectionPool()->getConnection();
}

bool MailStore::Begin(Connection *conn) { return conn && conn->update("START TRANSACTION"); }
bool MailStore::Commit(Connection *conn) { return conn && conn->update("COMMIT"); }
bool MailStore::Rollback(Connection *conn) { return conn && conn->update("ROLLBACK"); }

bool MailStore::EnsureTables() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (tables_ready_)
        return true;
    if (!ConnectionPool::getconnectionPool()->isInitialized()) {
        available_ = false;
        return false;
    }
    auto conn = GetConnection();
    if (!conn)
        return false;

    const char *sql_mail = "CREATE TABLE IF NOT EXISTS mail_instance ("
                           "mail_id BIGINT AUTO_INCREMENT PRIMARY KEY,"
                           "owner_scope VARCHAR(16) NOT NULL DEFAULT 'ROLE',"
                           "receiver_id BIGINT NOT NULL,"
                           "sender_type VARCHAR(16) NOT NULL DEFAULT 'SYSTEM',"
                           "sender_id BIGINT NOT NULL DEFAULT 0,"
                           "source_system VARCHAR(64) NOT NULL,"
                           "business_key VARCHAR(128) NOT NULL,"
                           "template_id VARCHAR(64) NOT NULL DEFAULT '',"
                           "template_version INT NOT NULL DEFAULT 1,"
                           "category VARCHAR(16) NOT NULL DEFAULT 'SYSTEM',"
                           "priority INT NOT NULL DEFAULT 0,"
                           "sender_name_snapshot VARCHAR(64) NOT NULL DEFAULT '',"
                           "title_snapshot VARCHAR(256) NOT NULL DEFAULT '',"
                           "body_snapshot TEXT NOT NULL,"
                           "read_state VARCHAR(16) NOT NULL DEFAULT 'UNREAD',"
                           "read_at BIGINT NULL,"
                           "visible_state VARCHAR(16) NOT NULL DEFAULT 'ACTIVE',"
                           "has_attachment TINYINT NOT NULL DEFAULT 0,"
                           "attachment_state VARCHAR(16) NOT NULL DEFAULT 'NONE',"
                           "is_favorite TINYINT NOT NULL DEFAULT 0,"
                           "sent_at BIGINT NOT NULL,"
                           "expire_at BIGINT NOT NULL,"
                           "deleted_at BIGINT NULL,"
                           "row_version BIGINT NOT NULL DEFAULT 1,"
                           "created_at BIGINT NOT NULL,"
                           "updated_at BIGINT NOT NULL,"
                           "UNIQUE KEY uk_mail_deliver (source_system, business_key, receiver_id),"
                           "KEY idx_mail_receiver_vis_sent (receiver_id, visible_state, sent_at),"
                           "KEY idx_mail_receiver_cat_read (receiver_id, category, read_state),"
                           "KEY idx_mail_expire (expire_at),"
                           "KEY idx_mail_attach_state (attachment_state),"
                           "KEY idx_mail_favorite (receiver_id, is_favorite)"
                           ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4";

    const char *sql_attach = "CREATE TABLE IF NOT EXISTS mail_attachment ("
                             "attachment_id BIGINT AUTO_INCREMENT PRIMARY KEY,"
                             "mail_id BIGINT NOT NULL,"
                             "slot_index INT NOT NULL,"
                             "asset_type VARCHAR(16) NOT NULL DEFAULT 'ITEM',"
                             "asset_id BIGINT NOT NULL,"
                             "count INT NOT NULL DEFAULT 1,"
                             "bind_type VARCHAR(16) NOT NULL DEFAULT 'NONE',"
                             "payload TEXT NOT NULL,"
                             "claim_state VARCHAR(16) NOT NULL DEFAULT 'UNCLAIMED',"
                             "asset_transaction_id VARCHAR(64) NOT NULL DEFAULT '',"
                             "claimed_at BIGINT NULL,"
                             "created_at BIGINT NOT NULL,"
                             "updated_at BIGINT NOT NULL,"
                             "UNIQUE KEY uk_mail_slot (mail_id, slot_index),"
                             "KEY idx_mail_attach_mail (mail_id)"
                             ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4";

    const char *sql_log = "CREATE TABLE IF NOT EXISTS mail_operation_log ("
                          "operation_id BIGINT AUTO_INCREMENT PRIMARY KEY,"
                          "mail_id BIGINT NOT NULL DEFAULT 0,"
                          "actor_id BIGINT NOT NULL,"
                          "operation_type VARCHAR(32) NOT NULL,"
                          "idempotency_key VARCHAR(128) NOT NULL,"
                          "before_state TEXT NOT NULL,"
                          "after_state TEXT NOT NULL,"
                          "result_code VARCHAR(64) NOT NULL,"
                          "trace_id VARCHAR(64) NOT NULL DEFAULT '',"
                          "created_at BIGINT NOT NULL,"
                          "UNIQUE KEY uk_mail_op_idem (idempotency_key),"
                          "KEY idx_mail_op_mail (mail_id),"
                          "KEY idx_mail_op_actor (actor_id, created_at)"
                          ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4";

    if (!conn->update(sql_mail) || !conn->update(sql_attach) || !conn->update(sql_log))
        return false;
    tables_ready_ = true;
    available_ = true;
    LOG_INFO << "MailStore: mail tables ready";
    return true;
}

bool MailStore::InsertMail(Connection *conn, const mail::MailInstanceRow &row, uint64_t *mail_id,
                           bool *duplicate) {
    if (!conn || !mail_id || !duplicate)
        return false;
    *duplicate = false;
    std::ostringstream sql;
    sql << "INSERT INTO mail_instance ("
        << "owner_scope,receiver_id,sender_type,sender_id,source_system,business_key,"
        << "template_id,template_version,category,priority,sender_name_snapshot,"
        << "title_snapshot,body_snapshot,read_state,read_at,visible_state,has_attachment,"
        << "attachment_state,is_favorite,sent_at,expire_at,deleted_at,row_version,"
        << "created_at,updated_at) VALUES ("
        << "'" << conn->EscapeSql(row.owner_scope) << "'," << row.receiver_id << ","
        << "'" << conn->EscapeSql(row.sender_type) << "'," << row.sender_id << ","
        << "'" << conn->EscapeSql(row.source_system) << "','" << conn->EscapeSql(row.business_key) << "',"
        << "'" << conn->EscapeSql(row.template_id) << "'," << row.template_version << ","
        << "'" << conn->EscapeSql(row.category) << "'," << row.priority << ","
        << "'" << conn->EscapeSql(row.sender_name_snapshot) << "',"
        << "'" << conn->EscapeSql(row.title_snapshot) << "',"
        << "'" << conn->EscapeSql(row.body_snapshot) << "',"
        << "'" << conn->EscapeSql(row.read_state) << "',";
    if (row.read_at > 0)
        sql << row.read_at;
    else
        sql << "NULL";
    sql << ",'" << conn->EscapeSql(row.visible_state) << "'," << (row.has_attachment ? 1 : 0) << ","
        << "'" << conn->EscapeSql(row.attachment_state) << "'," << (row.is_favorite ? 1 : 0) << ","
        << row.sent_at << "," << row.expire_at << ",";
    if (row.deleted_at > 0)
        sql << row.deleted_at;
    else
        sql << "NULL";
    sql << "," << row.row_version << "," << row.created_at << "," << row.updated_at << ")";

    if (!conn->update(sql.str())) {
        // 唯一键冲突视为重复投递
        MYSQL *raw = conn->raw();
        if (raw && mysql_errno(raw) == 1062) {
            *duplicate = true;
            return false;
        }
        return false;
    }
    MYSQL_RES *res = conn->query("SELECT LAST_INSERT_ID() AS id");
    if (!res)
        return false;
    MYSQL_ROW r = mysql_fetch_row(res);
    if (!r || !r[0]) {
        mysql_free_result(res);
        return false;
    }
    *mail_id = static_cast<uint64_t>(std::strtoull(r[0], nullptr, 10));
    mysql_free_result(res);
    return *mail_id > 0;
}

bool MailStore::InsertAttachment(Connection *conn, const mail::MailAttachmentRow &row) {
    if (!conn)
        return false;
    std::ostringstream sql;
    sql << "INSERT INTO mail_attachment (mail_id,slot_index,asset_type,asset_id,count,bind_type,"
        << "payload,claim_state,asset_transaction_id,claimed_at,created_at,updated_at) VALUES ("
        << row.mail_id << "," << row.slot_index << ",'" << conn->EscapeSql(row.asset_type) << "',"
        << row.asset_id << "," << row.count << ",'" << conn->EscapeSql(row.bind_type) << "','"
        << conn->EscapeSql(row.payload) << "','" << conn->EscapeSql(row.claim_state) << "','"
        << conn->EscapeSql(row.asset_transaction_id) << "',";
    if (row.claimed_at > 0)
        sql << row.claimed_at;
    else
        sql << "NULL";
    sql << "," << row.created_at << "," << row.updated_at << ")";
    return conn->update(sql.str());
}

bool MailStore::UpdateMailRow(Connection *conn, const mail::MailInstanceRow &row) {
    if (!conn)
        return false;
    std::ostringstream sql;
    sql << "UPDATE mail_instance SET read_state='" << conn->EscapeSql(row.read_state) << "',";
    if (row.read_at > 0)
        sql << "read_at=" << row.read_at << ",";
    else
        sql << "read_at=NULL,";
    sql << "visible_state='" << conn->EscapeSql(row.visible_state) << "',"
        << "attachment_state='" << conn->EscapeSql(row.attachment_state) << "',"
        << "is_favorite=" << (row.is_favorite ? 1 : 0) << ",";
    if (row.deleted_at > 0)
        sql << "deleted_at=" << row.deleted_at << ",";
    else
        sql << "deleted_at=NULL,";
    sql << "row_version=" << row.row_version << ",updated_at=" << row.updated_at
        << " WHERE mail_id=" << row.mail_id;
    return conn->update(sql.str());
}

bool MailStore::UpdateAttachmentsClaimed(Connection *conn, uint64_t mail_id,
                                         const std::string &asset_tx_id, int64_t claimed_at) {
    if (!conn)
        return false;
    std::ostringstream sql;
    sql << "UPDATE mail_attachment SET claim_state='CLAIMED',asset_transaction_id='"
        << conn->EscapeSql(asset_tx_id) << "',claimed_at=" << claimed_at << ",updated_at=" << claimed_at
        << " WHERE mail_id=" << mail_id;
    return conn->update(sql.str());
}

bool MailStore::UpdateAttachmentsClaimState(Connection *conn, uint64_t mail_id,
                                            const std::string &claim_state) {
    if (!conn)
        return false;
    std::ostringstream sql;
    sql << "UPDATE mail_attachment SET claim_state='" << conn->EscapeSql(claim_state)
        << "',updated_at=UNIX_TIMESTAMP() WHERE mail_id=" << mail_id;
    return conn->update(sql.str());
}

bool MailStore::InsertOpLog(Connection *conn, const MailOpLogRow &row) {
    if (!conn)
        return false;
    std::ostringstream sql;
    sql << "INSERT INTO mail_operation_log (mail_id,actor_id,operation_type,idempotency_key,"
        << "before_state,after_state,result_code,trace_id,created_at) VALUES (" << row.mail_id
        << "," << row.actor_id << ",'" << conn->EscapeSql(row.operation_type) << "','"
        << conn->EscapeSql(row.idempotency_key) << "','" << conn->EscapeSql(row.before_state) << "','"
        << conn->EscapeSql(row.after_state) << "','" << conn->EscapeSql(row.result_code) << "','"
        << conn->EscapeSql(row.trace_id) << "'," << row.created_at << ")";
    return conn->update(sql.str());
}

bool MailStore::MarkExpiredBatch(int64_t now_utc, int limit, int *affected) {
    if (!affected || !EnsureTables())
        return false;
    *affected = 0;
    auto conn = GetConnection();
    if (!conn)
        return false;
    std::ostringstream sql;
    // 未领或领取中的附件不因到期改成 EXPIRED：领取会被拒绝，等于静默扣掉奖励。
    // 产品未定义退回/补偿前，这些邮件保持 ACTIVE，玩家仍可领取。
    sql << "UPDATE mail_instance SET visible_state='EXPIRED',updated_at=" << now_utc
        << ",row_version=row_version+1 WHERE visible_state='ACTIVE' AND expire_at>0 AND expire_at<="
        << now_utc << " AND attachment_state NOT IN ('UNCLAIMED','CLAIMING') LIMIT " << limit;
    if (!conn->update(sql.str()))
        return false;
    *affected = static_cast<int>(mysql_affected_rows(conn->raw()));
    return true;
}
