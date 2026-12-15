/**
 * @file MailServiceFlags.cpp
 * @brief 单封邮件的已读与收藏操作。保留各自的幂等重放及提交顺序。
 */
#include "MailService.h"

#include "Connection.h"
#include "MailConfig.h"
#include "MailServiceInternal.h"
#include "MailStore.h"

bool MailService::HandleMailRead(const game::MailReadReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_mail_read();
    const int64_t now = NowUtc();
    body->set_server_time_utc(now);
    if (req.idempotency_key().empty()) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInvalidArgument);
        body->set_message("idempotency_key required");
        rsp->set_message(body->message());
        return false;
    }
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
        std::string ec, msg;
        const bool replay =
            ReplayOpOrConflict(existed, req.player_id(), req.mail_id(), "READ", &ec, &msg);
        rsp->set_ok(replay);
        body->set_ok(replay);
        body->set_error_code(ec);
        body->set_message(msg);
        body->set_mailbox_version(MailboxVersion(req.player_id()));
        rsp->set_message(body->message());
        return replay;
    }
    mail::MailInstanceRow row;
    if (!MailStore::Instance().LoadMail(req.mail_id(), &row) ||
        row.receiver_id != req.player_id()) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(row.mail_id ? mail::err::kPermissionDenied : mail::err::kMailNotFound);
        body->set_message("not found or denied");
        rsp->set_message(body->message());
        return false;
    }
    TouchExpireIfNeeded(&row, now);
    if (row.visible_state == "EXPIRED") {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kMailExpired);
        body->set_message("expired");
        rsp->set_message(body->message());
        return false;
    }
    if (row.visible_state == "REVOKED") {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kMailRevoked);
        body->set_message("revoked");
        rsp->set_message(body->message());
        return false;
    }
    auto conn = MailStore::Instance().GetConnection();
    if (!conn) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInternal);
        body->set_message("db");
        rsp->set_message(body->message());
        return false;
    }
    if (!MailStore::Instance().Begin(conn.get())) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInternal);
        body->set_message("begin failed");
        rsp->set_message(body->message());
        return false;
    }
    if (row.read_state != "READ") {
        row.read_state = "READ";
        row.read_at = now;
        row.updated_at = now;
        row.row_version += 1;
        if (!MailStore::Instance().UpdateMailRow(conn.get(), row)) {
            MailStore::Instance().Rollback(conn.get());
            rsp->set_ok(false);
            body->set_ok(false);
            body->set_error_code(mail::err::kInternal);
            body->set_message("update failed");
            rsp->set_message(body->message());
            return false;
        }
    }
    MailOpLogRow op;
    op.mail_id = row.mail_id;
    op.actor_id = req.player_id();
    op.operation_type = "READ";
    op.idempotency_key = req.idempotency_key();
    op.before_state = "{\"read\":\"UNREAD\"}";
    op.after_state = "{\"read\":\"READ\"}";
    op.result_code = mail::err::kOk;
    op.created_at = now;
    if (!MailStore::Instance().InsertOpLog(conn.get(), op) ||
        !MailStore::Instance().Commit(conn.get())) {
        MailStore::Instance().Rollback(conn.get());
        MailOpLogRow raced;
        const MailLookup again =
            MailStore::Instance().FindOpByIdempotency(req.idempotency_key(), &raced);
        if (again == MailLookup::kHit) {
            std::string ec, msg;
            const bool replay =
                ReplayOpOrConflict(raced, req.player_id(), req.mail_id(), "READ", &ec, &msg);
            rsp->set_ok(replay);
            body->set_ok(replay);
            body->set_error_code(ec);
            body->set_message(msg);
            rsp->set_message(msg);
            return replay;
        }
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInternal);
        body->set_message("idempotency write failed");
        rsp->set_message(body->message());
        return false;
    }
    BumpVersion(req.player_id());
    body->set_ok(true);
    body->set_error_code(mail::err::kOk);
    body->set_message("ok");
    body->set_read_at(row.read_at > 0 ? row.read_at : now);
    body->set_mailbox_version(MailboxVersion(req.player_id()));
    rsp->set_ok(true);
    rsp->set_message("ok");
    return true;
}

bool MailService::HandleMailFavorite(const game::MailFavoriteReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_mail_favorite();
    body->set_server_time_utc(NowUtc());
    const char *fav_op = req.favorite() ? "FAVORITE" : "UNFAVORITE";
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
            std::string ec, msg;
            const bool replay =
                ReplayOpOrConflict(existed, req.player_id(), req.mail_id(), fav_op, &ec, &msg);
            rsp->set_ok(replay);
            body->set_ok(replay);
            body->set_error_code(ec);
            body->set_message(msg);
            body->set_is_favorite(req.favorite());
            body->set_mailbox_version(MailboxVersion(req.player_id()));
            rsp->set_message(msg);
            return replay;
        }
    }
    mail::MailInstanceRow row;
    if (!MailStore::Instance().LoadMail(req.mail_id(), &row) ||
        row.receiver_id != req.player_id()) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kPermissionDenied);
        body->set_message("denied");
        rsp->set_message(body->message());
        return false;
    }
    auto conn = MailStore::Instance().GetConnection();
    if (!conn || !MailStore::Instance().Begin(conn.get())) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInternal);
        body->set_message("db");
        rsp->set_message(body->message());
        return false;
    }
    mail::MailInstanceRow locked;
    const MailLookup locked_lookup =
        MailStore::Instance().LookupMailForUpdate(conn.get(), req.mail_id(), &locked);
    if (locked_lookup != MailLookup::kHit || locked.receiver_id != req.player_id()) {
        MailStore::Instance().Rollback(conn.get());
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(locked_lookup == MailLookup::kError ? mail::err::kInternal
                                                                 : mail::err::kPermissionDenied);
        body->set_message("denied");
        rsp->set_message(body->message());
        return false;
    }
    if (req.favorite() && !locked.is_favorite) {
        int fav = 0;
        if (!MailStore::Instance().CountFavoritesForUpdate(conn.get(), req.player_id(), &fav)) {
            MailStore::Instance().Rollback(conn.get());
            rsp->set_ok(false);
            body->set_ok(false);
            body->set_error_code(mail::err::kInternal);
            body->set_message("favorite count failed");
            rsp->set_message(body->message());
            return false;
        }
        if (fav >= MailConfig::Instance().Values().favorite_max) {
            MailStore::Instance().Rollback(conn.get());
            rsp->set_ok(false);
            body->set_ok(false);
            body->set_error_code(mail::err::kFavoriteLimit);
            body->set_message("favorite limit");
            rsp->set_message(body->message());
            return false;
        }
    }
    locked.is_favorite = req.favorite();
    locked.updated_at = NowUtc();
    locked.row_version += 1;
    if (!MailStore::Instance().UpdateMailRow(conn.get(), locked)) {
        MailStore::Instance().Rollback(conn.get());
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInternal);
        body->set_message("update failed");
        rsp->set_message(body->message());
        return false;
    }
    if (!req.idempotency_key().empty()) {
        MailOpLogRow op;
        op.mail_id = locked.mail_id;
        op.actor_id = req.player_id();
        op.operation_type = fav_op;
        op.idempotency_key = req.idempotency_key();
        op.before_state = "{}";
        op.after_state = req.favorite() ? "{\"favorite\":1}" : "{\"favorite\":0}";
        op.result_code = mail::err::kOk;
        op.created_at = NowUtc();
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
    row = locked;
    BumpVersion(req.player_id());
    body->set_ok(true);
    body->set_error_code(mail::err::kOk);
    body->set_message("ok");
    body->set_is_favorite(row.is_favorite);
    body->set_mailbox_version(MailboxVersion(req.player_id()));
    rsp->set_ok(true);
    rsp->set_message("ok");
    return true;
}
