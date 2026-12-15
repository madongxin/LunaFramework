/**
 * @file MailServiceQuery.cpp
 * @brief 邮箱摘要、列表与详情。查询触发的过期检查仍在原位置执行。
 */
#include "MailService.h"

#include "MailConfig.h"
#include "MailServiceInternal.h"
#include "MailStore.h"

#include <vector>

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
    if (!MailStore::Instance().Summarize(req.player_id(), now, MailboxVersion(req.player_id()), &us,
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
    if (!MailStore::Instance().ListMails(req.player_id(), f, &items, &next)) {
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
    const MailLookup loaded = MailStore::Instance().LookupMail(req.mail_id(), &row);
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
    if (!MailStore::Instance().LoadAttachments(row.mail_id, &atts)) {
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
