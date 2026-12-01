/**
 * @file MailServiceQuery.cpp
 * @brief 邮箱摘要、列表、详情、已读、收藏与批量删除。
 * 从 MailService.cpp 原样搬迁。
 */
/**
 * @file MailService.cpp
 * @brief 邮件投递/列表/领取（含异步 GameDB claim）实现
 */

#include "MailService.h"

#include "AsyncMysqlGameDbRepository.h"
#include "Connection.h"
#include "GameDbRepository.h"
#include "FormalMode.h"
#include "GameLogic.h"
#include "IGameDbRepository.h"
#include "Logging.h"
#include "MailConfig.h"
#include "MailStore.h"
#include "PlayerAccountStore.h"
#include "PlayerProfileStore.h"
#include "PlayerSerialQueue.h"
#include "Utf8Text.h"

#include "RedisPool.h"
#include "SessionStore.h"
#include "GameLogicPush.h"
#include "SessionRpcClient.h"
#include "session.pb.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <set>
#include <sstream>
#include <utility>
#include <vector>

#include "MailServiceInternal.h"

void MailService::FillMailBrief(const mail::MailInstanceRow &row, game::MailBrief *out) {
    out->set_mail_id(row.mail_id);
    out->set_category(row.category);
    out->set_priority(row.priority);
    out->set_title(row.title_snapshot);
    out->set_sender_name(row.sender_name_snapshot);
    out->set_read_state(row.read_state);
    out->set_visible_state(row.visible_state);
    out->set_attachment_state(row.attachment_state);
    out->set_has_attachment(row.has_attachment);
    out->set_is_favorite(row.is_favorite);
    out->set_sent_at(row.sent_at);
    out->set_expire_at(row.expire_at);
    out->set_row_version(row.row_version);
}

void MailService::FillMailDetail(const mail::MailInstanceRow &row,
                                 const std::vector<mail::MailAttachmentRow> &atts,
                                 game::MailDetail *out) {
    FillMailBrief(row, out->mutable_brief());
    out->set_body(row.body_snapshot);
    out->clear_attachments();
    for (const auto &a : atts) {
        auto *d = out->add_attachments();
        d->set_slot_index(static_cast<uint32_t>(a.slot_index));
        d->set_asset_type(a.asset_type);
        d->set_asset_id(a.asset_id);
        d->set_count(a.count);
        d->set_bind_type(a.bind_type);
        d->set_payload(a.payload);
        d->set_claim_state(a.claim_state);
    }
    out->clear_allowed_actions();
    if (row.visible_state == "ACTIVE") {
        if (row.read_state == "UNREAD")
            out->add_allowed_actions("READ");
        if (row.attachment_state == "UNCLAIMED")
            out->add_allowed_actions("CLAIM");
        out->add_allowed_actions(row.is_favorite ? "UNFAVORITE" : "FAVORITE");
        if (row.attachment_state != "UNCLAIMED" && row.attachment_state != "CLAIMING")
            out->add_allowed_actions("DELETE");
    }
}

bool MailService::HandleMailboxSummary(const game::MailboxSummaryReq &req,
                                       game::GameResponse *rsp) {
    auto *body = rsp->mutable_mailbox_summary();
    const int64_t now = NowUtc();
    body->set_server_time_utc(now);
    if (!ready_ && !Init()) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInternal);
        body->set_message("mail not ready");
        rsp->set_message(body->message());
        return false;
    }
    ScanExpire(50);
    int us = 0, ua = 0, uso = 0, ut = 0, unc = 0, exp = 0, cur = 0;
    IMailStore &mail_store_40 = MailStore::Instance();
    if (!mail_store_40.Summarize(req.player_id(), now, MailboxVersion(req.player_id()), &us,
                                         &ua, &uso, &ut, &unc, &exp, &cur)) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInternal);
        body->set_message("summarize failed");
        rsp->set_message(body->message());
        return false;
    }
    const auto &cfg = MailConfig::Instance().Values();
    body->set_ok(true);
    body->set_error_code(mail::err::kOk);
    body->set_message("ok");
    body->set_unread_system(static_cast<uint32_t>(us));
    body->set_unread_activity(static_cast<uint32_t>(ua));
    body->set_unread_social(static_cast<uint32_t>(uso));
    body->set_unread_trade(static_cast<uint32_t>(ut));
    body->set_unclaimed_attachment(static_cast<uint32_t>(unc));
    body->set_expiring_soon(static_cast<uint32_t>(exp));
    body->set_current_count(static_cast<uint32_t>(cur));
    body->set_max_capacity(static_cast<uint32_t>(cfg.mailbox_capacity));
    body->set_mailbox_version(MailboxVersion(req.player_id()));
    rsp->set_ok(true);
    rsp->set_message("ok");
    return true;
}

bool MailService::HandleMailList(const game::MailListReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_mail_list();
    const int64_t now = NowUtc();
    body->set_server_time_utc(now);
    if (!ready_ && !Init()) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInternal);
        body->set_message("mail not ready");
        rsp->set_message(body->message());
        return false;
    }
    ScanExpire(50);
    MailListFilter f;
    f.category = req.category();
    f.only_unread = req.unread();
    f.only_has_attachment = req.has_attachment();
    f.only_unclaimed = req.unclaimed();
    f.only_expiring_soon = req.expiring_soon();
    f.only_favorite = req.favorite();
    f.keyword = req.keyword();
    f.cursor = req.cursor();
    f.limit = req.limit() > 0 ? req.limit() : MailConfig::Instance().Values().page_size_default;
    std::vector<MailListItem> items;
    std::string next;
    IMailStore &mail_store_39 = MailStore::Instance();
    if (!mail_store_39.ListMails(req.player_id(), f, &items, &next)) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInternal);
        body->set_message("list failed");
        rsp->set_message(body->message());
        return false;
    }
    for (const auto &it : items) {
        mail::MailInstanceRow row = it.row;
        TouchExpireIfNeeded(&row, now);
        if (row.visible_state != "ACTIVE")
            continue;
        FillMailBrief(row, body->add_mails());
    }
    body->set_next_cursor(next);
    body->set_mailbox_version(MailboxVersion(req.player_id()));
    body->set_ok(true);
    body->set_error_code(mail::err::kOk);
    body->set_message("ok");
    rsp->set_ok(true);
    rsp->set_message("ok");
    return true;
}

bool MailService::HandleMailGet(const game::MailGetReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_mail_get();
    const int64_t now = NowUtc();
    body->set_server_time_utc(now);
    mail::MailInstanceRow row;
    IMailStore &mail_store_38 = MailStore::Instance();
    const MailLookup loaded = mail_store_38.LookupMail(req.mail_id(), &row);
    if (loaded == MailLookup::kError) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInternal);
        body->set_message("mail lookup failed");
        rsp->set_message(body->message());
        return false;
    }
    if (loaded == MailLookup::kMiss) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kMailNotFound);
        body->set_message("mail not found");
        rsp->set_message(body->message());
        return false;
    }
    if (row.receiver_id != req.player_id()) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kPermissionDenied);
        body->set_message("permission denied");
        rsp->set_message(body->message());
        return false;
    }
    TouchExpireIfNeeded(&row, now);
    std::vector<mail::MailAttachmentRow> atts;
    IMailStore &mail_store_37 = MailStore::Instance();
    if (!mail_store_37.LoadAttachments(row.mail_id, &atts)) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInternal);
        body->set_message("attachment lookup failed");
        rsp->set_message(body->message());
        return false;
    }
    FillMailDetail(row, atts, body->mutable_mail());
    if (!FillDetailReceipt(req.player_id(), row, body->mutable_mail())) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInternal);
        body->set_message("claim receipt lookup failed");
        rsp->set_message(body->message());
        return false;
    }
    body->set_mailbox_version(MailboxVersion(req.player_id()));
    body->set_ok(true);
    body->set_error_code(mail::err::kOk);
    body->set_message("ok");
    rsp->set_ok(true);
    rsp->set_message("ok");
    return true;
}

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
        IMailStore &mail_store_36 = MailStore::Instance();
    const MailLookup prior =
        mail_store_36.FindOpByIdempotency(req.idempotency_key(), &existed);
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
    IMailStore &mail_store_35 = MailStore::Instance();
    if (!mail_store_35.LoadMail(req.mail_id(), &row) ||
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
    IMailStore &mail_store_34 = MailStore::Instance();
    auto conn = mail_store_34.GetConnection();
    if (!conn) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInternal);
        body->set_message("db");
        rsp->set_message(body->message());
        return false;
    }
    IMailStore &mail_store_33 = MailStore::Instance();
    if (!mail_store_33.Begin(conn.get())) {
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
        IMailStore &mail_store_32 = MailStore::Instance();
        if (!mail_store_32.UpdateMailRow(conn.get(), row)) {
            IMailStore &mail_store_31 = MailStore::Instance();
            mail_store_31.Rollback(conn.get());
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
    IMailStore &mail_store_30 = MailStore::Instance();
        IMailStore &mail_store_29 = MailStore::Instance();
    if (!mail_store_30.InsertOpLog(conn.get(), op) ||
        !mail_store_29.Commit(conn.get())) {
        IMailStore &mail_store_28 = MailStore::Instance();
        mail_store_28.Rollback(conn.get());
        MailOpLogRow raced;
            IMailStore &mail_store_27 = MailStore::Instance();
        const MailLookup again =
            mail_store_27.FindOpByIdempotency(req.idempotency_key(), &raced);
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
            IMailStore &mail_store_26 = MailStore::Instance();
        const MailLookup prior =
            mail_store_26.FindOpByIdempotency(req.idempotency_key(), &existed);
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
    IMailStore &mail_store_25 = MailStore::Instance();
    if (!mail_store_25.LoadMail(req.mail_id(), &row) ||
        row.receiver_id != req.player_id()) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kPermissionDenied);
        body->set_message("denied");
        rsp->set_message(body->message());
        return false;
    }
    IMailStore &mail_store_24 = MailStore::Instance();
    auto conn = mail_store_24.GetConnection();
    IMailStore &mail_store_23 = MailStore::Instance();
    if (!conn || !mail_store_23.Begin(conn.get())) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInternal);
        body->set_message("db");
        rsp->set_message(body->message());
        return false;
    }
    mail::MailInstanceRow locked;
        IMailStore &mail_store_22 = MailStore::Instance();
    const MailLookup locked_lookup =
        mail_store_22.LookupMailForUpdate(conn.get(), req.mail_id(), &locked);
    if (locked_lookup != MailLookup::kHit || locked.receiver_id != req.player_id()) {
        IMailStore &mail_store_21 = MailStore::Instance();
        mail_store_21.Rollback(conn.get());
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
        IMailStore &mail_store_20 = MailStore::Instance();
        if (!mail_store_20.CountFavoritesForUpdate(conn.get(), req.player_id(), &fav)) {
            IMailStore &mail_store_19 = MailStore::Instance();
            mail_store_19.Rollback(conn.get());
            rsp->set_ok(false);
            body->set_ok(false);
            body->set_error_code(mail::err::kInternal);
            body->set_message("favorite count failed");
            rsp->set_message(body->message());
            return false;
        }
        if (fav >= MailConfig::Instance().Values().favorite_max) {
            IMailStore &mail_store_18 = MailStore::Instance();
            mail_store_18.Rollback(conn.get());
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
    IMailStore &mail_store_17 = MailStore::Instance();
    if (!mail_store_17.UpdateMailRow(conn.get(), locked)) {
        IMailStore &mail_store_16 = MailStore::Instance();
        mail_store_16.Rollback(conn.get());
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
        IMailStore &mail_store_15 = MailStore::Instance();
        if (!mail_store_15.InsertOpLog(conn.get(), op)) {
            IMailStore &mail_store_14 = MailStore::Instance();
            mail_store_14.Rollback(conn.get());
            rsp->set_ok(false);
            body->set_ok(false);
            body->set_error_code(mail::err::kInternal);
            body->set_message("idempotency write failed");
            rsp->set_message(body->message());
            return false;
        }
    }
    IMailStore &mail_store_13 = MailStore::Instance();
    if (!mail_store_13.Commit(conn.get())) {
        IMailStore &mail_store_12 = MailStore::Instance();
        mail_store_12.Rollback(conn.get());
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
            IMailStore &mail_store_11 = MailStore::Instance();
        const MailLookup prior =
            mail_store_11.FindOpByIdempotency(req.idempotency_key(), &existed);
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
    IMailStore &mail_store_10 = MailStore::Instance();
    auto conn = mail_store_10.GetConnection();
    IMailStore &mail_store_9 = MailStore::Instance();
    if (!conn || !mail_store_9.Begin(conn.get())) {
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
        IMailStore &mail_store_8 = MailStore::Instance();
        const MailLookup loaded = mail_store_8.LookupMailForUpdate(conn.get(), mid, &row);
        if (loaded == MailLookup::kError) {
            IMailStore &mail_store_7 = MailStore::Instance();
            mail_store_7.Rollback(conn.get());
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
        IMailStore &mail_store_6 = MailStore::Instance();
        if (!mail_store_6.UpdateMailRow(conn.get(), row)) {
            IMailStore &mail_store_5 = MailStore::Instance();
            mail_store_5.Rollback(conn.get());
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
        IMailStore &mail_store_4 = MailStore::Instance();
        if (!mail_store_4.InsertOpLog(conn.get(), op)) {
            IMailStore &mail_store_3 = MailStore::Instance();
            mail_store_3.Rollback(conn.get());
            rsp->set_ok(false);
            body->set_ok(false);
            body->set_error_code(mail::err::kInternal);
            body->set_message("idempotency write failed");
            rsp->set_message(body->message());
            return false;
        }
    }
    IMailStore &mail_store_2 = MailStore::Instance();
    if (!mail_store_2.Commit(conn.get())) {
        IMailStore &mail_store_1 = MailStore::Instance();
        mail_store_1.Rollback(conn.get());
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
