/**
 * @file MailServiceBatch.cpp
 * @brief 批量已读复用单封处理；批量删除在原事务内记录结果。
 */
#include "MailService.h"

#include "Connection.h"
#include "MailConfig.h"
#include "MailServiceInternal.h"
#include "MailStore.h"

#include <cstdlib>
#include <set>
#include <vector>

bool MailService::HandleMailBatchRead(const game::MailBatchReadReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_mail_batch_read();
    body->set_server_time_utc(NowUtc());
    const int maxn = MailConfig::Instance().Values().batch_op_max;
    if (req.mail_ids_size() <= 0 || req.mail_ids_size() > maxn) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInvalidArgument);
        body->set_message("batch size");
        rsp->set_message(body->message());
        return false;
    }
    uint32_t ok_n = 0;
    for (int i = 0; i < req.mail_ids_size(); ++i) {
        game::GameResponse tmp;
        game::MailReadReq one;
        one.set_player_id(req.player_id());
        one.set_mail_id(req.mail_ids(i));
        one.set_idempotency_key(req.idempotency_key() + ":" + std::to_string(req.player_id()) +
                                ":read:" + std::to_string(req.mail_ids(i)));
        if (HandleMailRead(one, &tmp))
            ++ok_n;
    }
    body->set_ok(true);
    body->set_error_code(mail::err::kOk);
    body->set_message("ok");
    body->set_success_count(ok_n);
    body->set_mailbox_version(MailboxVersion(req.player_id()));
    rsp->set_ok(true);
    rsp->set_message("ok");
    return true;
}

bool MailService::HandleMailBatchDelete(const game::MailBatchDeleteReq &req,
                                        game::GameResponse *rsp) {
    auto *body = rsp->mutable_mail_batch_delete();
    body->set_server_time_utc(NowUtc());
    const int maxn = MailConfig::Instance().Values().batch_op_max;
    if (req.mail_ids_size() <= 0 || req.mail_ids_size() > maxn) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInvalidArgument);
        body->set_message("batch size");
        rsp->set_message(body->message());
        return false;
    }
    const std::string fingerprint = CanonicalMailIds(req.mail_ids());
    const uint64_t anchor =
        fingerprint.empty()
            ? 0
            : static_cast<uint64_t>(std::strtoull(fingerprint.c_str(), nullptr, 10));
    if (!req.idempotency_key().empty()) {
        MailOpLogRow existed;
        const MailLookup prior =
            MailStore::Instance().FindOpByIdempotency(req.idempotency_key(), &existed);
        if (prior == MailLookup::kError) {
            rsp->set_ok(false);
            body->set_ok(false);
            body->set_error_code(mail::err::kInternal);
            body->set_message("idempotency lookup failed");
            rsp->set_message(body->message());
            return false;
        }
        if (prior == MailLookup::kHit) {
            if (!mail::OpIntentMatches(existed.actor_id, existed.mail_id, existed.operation_type,
                                       req.player_id(), anchor, "BATCH_DELETE") ||
                existed.after_state.find("ids=" + fingerprint + ";") != 0) {
                rsp->set_ok(false);
                body->set_ok(false);
                body->set_error_code(mail::err::kIdempotencyConflict);
                body->set_message("idempotency key reused");
                rsp->set_message(body->message());
                return false;
            }
            FillBatchDeleteReplay(existed.after_state, body);
            body->set_ok(existed.result_code == mail::err::kOk);
            body->set_error_code(existed.result_code);
            body->set_message("idempotent");
            body->set_mailbox_version(MailboxVersion(req.player_id()));
            rsp->set_ok(body->ok());
            rsp->set_message(body->message());
            return body->ok();
        }
    }
    const int64_t now = NowUtc();
    auto conn = MailStore::Instance().GetConnection();
    if (!conn || !MailStore::Instance().Begin(conn.get())) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInternal);
        body->set_message("db");
        rsp->set_message(body->message());
        return false;
    }
    uint32_t ok_n = 0;
    std::vector<uint64_t> failed;
    std::set<uint64_t> seen;
    for (int i = 0; i < req.mail_ids_size(); ++i)
        seen.insert(req.mail_ids(i));
    for (uint64_t mid : seen) {
        mail::MailInstanceRow row;
        const MailLookup loaded = MailStore::Instance().LookupMailForUpdate(conn.get(), mid, &row);
        if (loaded == MailLookup::kError) {
            MailStore::Instance().Rollback(conn.get());
            rsp->set_ok(false);
            body->set_ok(false);
            body->set_error_code(mail::err::kInternal);
            body->set_message("mail lookup failed");
            rsp->set_message(body->message());
            return false;
        }
        if (loaded != MailLookup::kHit || row.receiver_id != req.player_id() ||
            row.attachment_state == "UNCLAIMED" || row.attachment_state == "CLAIMING" ||
            row.visible_state != "ACTIVE") {
            failed.push_back(mid);
            continue;
        }
        row.visible_state = "SOFT_DELETED";
        row.deleted_at = now;
        row.updated_at = now;
        row.row_version += 1;
        if (!MailStore::Instance().UpdateMailRow(conn.get(), row)) {
            MailStore::Instance().Rollback(conn.get());
            rsp->set_ok(false);
            body->set_ok(false);
            body->set_error_code(mail::err::kInternal);
            body->set_message("delete failed");
            rsp->set_message(body->message());
            return false;
        }
        ++ok_n;
    }
    std::string failed_text;
    for (uint64_t mid : failed) {
        if (!failed_text.empty())
            failed_text.push_back(',');
        failed_text += std::to_string(mid);
        body->add_failed_mail_ids(mid);
    }
    if (!req.idempotency_key().empty()) {
        MailOpLogRow op;
        op.mail_id = anchor;
        op.actor_id = req.player_id();
        op.operation_type = "BATCH_DELETE";
        op.idempotency_key = req.idempotency_key();
        op.before_state = "{}";
        op.after_state =
            "ids=" + fingerprint + ";ok=" + std::to_string(ok_n) + ";failed=" + failed_text;
        op.result_code = mail::err::kOk;
        op.created_at = now;
        if (!MailStore::Instance().InsertOpLog(conn.get(), op)) {
            MailStore::Instance().Rollback(conn.get());
            rsp->set_ok(false);
            body->set_ok(false);
            body->set_error_code(mail::err::kInternal);
            body->set_message("idempotency write failed");
            rsp->set_message(body->message());
            return false;
        }
    }
    if (!MailStore::Instance().Commit(conn.get())) {
        MailStore::Instance().Rollback(conn.get());
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInternal);
        body->set_message("commit failed");
        rsp->set_message(body->message());
        return false;
    }
    BumpVersion(req.player_id());
    body->set_ok(true);
    body->set_error_code(mail::err::kOk);
    body->set_message("ok");
    body->set_success_count(ok_n);
    body->set_mailbox_version(MailboxVersion(req.player_id()));
    rsp->set_ok(true);
    rsp->set_message("ok");
    return true;
}
