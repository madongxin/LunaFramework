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

MailService &MailService::Instance() {
    static MailService g;
    return g;
}

int64_t MailService::NowUtc() const {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

bool MailService::Init() {
    MailConfig::Instance().LoadFromConfig();
    IMailStore &store = MailStore::Instance();
    if (!store.EnsureTables()) {
        LOG_WARN << "MailService: EnsureTables failed";
        ready_ = false;
        return false;
    }
    // 独立 GameDB 时由 Bootstrap 先 Set(BrpcGameDbRepository)；否则起本地 AsyncMysql
    if (!GameDbRepository::Get()) {
        if (!AsyncMysqlGameDbRepository::Instance().started())
            AsyncMysqlGameDbRepository::Instance().Start(2);
    }
    if (!GameDbRepository::Get()) {
        LOG_WARN << "MailService: GameDB not available";
        ready_ = false;
        return false;
    }
    ready_ = true;
    LOG_INFO << "MailService: ready (GameDB claim path)";
    return true;
}

int64_t MailService::MailboxVersion(uint64_t player_id) const {
    std::lock_guard<std::mutex> lk(ver_mu_);
    auto it = mailbox_version_.find(player_id);
    return it == mailbox_version_.end() ? 1 : it->second;
}

void MailService::BumpVersion(uint64_t player_id) {
    std::lock_guard<std::mutex> lk(ver_mu_);
    auto it = mailbox_version_.find(player_id);
    const int64_t cur = it == mailbox_version_.end() ? 1 : it->second;
    mailbox_version_[player_id] = cur + 1;
}

bool MailService::TouchExpireIfNeeded(mail::MailInstanceRow *row, int64_t now) {
    if (!row || row->visible_state != "ACTIVE")
        return false;
    if (mail::PreserveAttachmentOnExpire(row->attachment_state))
        return false;
    if (!mail::IsExpiredAt(row->expire_at, now))
        return false;
    if (!mail::CanTransitVisible(mail::VisibleState::kActive, mail::VisibleState::kExpired))
        return false;
    IMailStore &mail_store_21 = MailStore::Instance();
    auto conn = mail_store_21.GetConnection();
    if (!conn)
        return false;
    row->visible_state = "EXPIRED";
    row->updated_at = now;
    row->row_version += 1;
    IMailStore &mail_store_20 = MailStore::Instance();
    return mail_store_20.UpdateMailRow(conn.get(), *row);
}

bool MailService::SoftDeleteMail(uint64_t mail_id, uint64_t /*actor_id*/, int64_t now) {
    mail::MailInstanceRow row;
    IMailStore &mail_store_19 = MailStore::Instance();
    if (!mail_store_19.LoadMail(mail_id, &row))
        return false;
    IMailStore &mail_store_18 = MailStore::Instance();
    auto conn = mail_store_18.GetConnection();
    if (!conn)
        return false;
    row.visible_state = "SOFT_DELETED";
    row.deleted_at = now;
    row.updated_at = now;
    row.row_version += 1;
    IMailStore &mail_store_17 = MailStore::Instance();
    return mail_store_17.UpdateMailRow(conn.get(), row);
}

bool MailService::EnsureCapacityForDeliver(uint64_t receiver_id, std::string *error_code,
                                           std::string *message) {
    const auto &cfg = MailConfig::Instance().Values();
    int count = 0;
    IMailStore &mail_store_16 = MailStore::Instance();
    if (!mail_store_16.CountActiveMails(receiver_id, &count)) {
        *error_code = mail::err::kInternal;
        *message = "count mailbox failed";
        return false;
    }
    if (count < cfg.mailbox_overflow)
        return true;

    // 尝试自动清理到 overflow 以下，优先清到 capacity
    const int need = count - cfg.mailbox_capacity + 1;
    std::vector<uint64_t> victims;
    IMailStore &mail_store_15 = MailStore::Instance();
    if (!mail_store_15.SelectAutoCleanupCandidates(receiver_id, NowUtc(), cfg.protect_hours,
                                                           need + 5, &victims)) {
        *error_code = mail::err::kInternal;
        *message = "cleanup query failed";
        return false;
    }
    const int64_t now = NowUtc();
    for (uint64_t id : victims) {
        SoftDeleteMail(id, 0, now);
        IMailStore &mail_store_14 = MailStore::Instance();
        if (!mail_store_14.CountActiveMails(receiver_id, &count))
            break;
        if (count < cfg.mailbox_overflow)
            break;
    }
    IMailStore &mail_store_13 = MailStore::Instance();
    if (!mail_store_13.CountActiveMails(receiver_id, &count)) {
        *error_code = mail::err::kInternal;
        *message = "recount failed";
        return false;
    }
    if (count >= cfg.mailbox_overflow) {
        *error_code = mail::err::kMailboxFull;
        *message = "mailbox full even after cleanup";
        return false;
    }
    return true;
}

/** 系统投递；business_key 幂等；容量不足失败。 */
bool MailService::Deliver(const mail::DeliverRequest &req, uint64_t *mail_id,
                          std::string *error_code, std::string *message) {
    if (!ready_ && !Init()) {
        *error_code = mail::err::kInternal;
        *message = "mail service not ready";
        return false;
    }
    if (!mail_id || !error_code || !message) {
        return false;
    }
    if (req.source_system.empty() || req.business_key.empty() || req.receiver_id == 0 ||
        req.title.empty()) {
        *error_code = mail::err::kInvalidArgument;
        *message = "source_system, business_key, receiver_id, title required";
        return false;
    }
    if (req.receiver_type != "ROLE" && !req.receiver_type.empty()) {
        // 首期仅 ROLE；ACCOUNT 字段预留
        if (req.receiver_type != "ACCOUNT") {
            *error_code = mail::err::kInvalidArgument;
            *message = "receiver_type invalid";
            return false;
        }
        *error_code = mail::err::kInvalidArgument;
        *message = "ACCOUNT scope not implemented in phase1";
        return false;
    }
    mail::Category cat;
    if (!mail::ParseCategory(req.category, &cat)) {
        *error_code = mail::err::kInvalidArgument;
        *message = "invalid category";
        return false;
    }
    for (const auto &a : req.attachments) {
        if (a.asset_type != "ITEM" || a.asset_id == 0 || a.count == 0) {
            *error_code = mail::err::kInvalidAttachment;
            *message = "only ITEM attachments supported";
            return false;
        }
    }

    mail::MailInstanceRow existing;
    IMailStore &mail_store_12 = MailStore::Instance();
    const MailLookup prior = mail_store_12.FindByBusinessKey(
        req.source_system, req.business_key, req.receiver_id, &existing);
    if (prior == MailLookup::kError) {
        *error_code = mail::err::kInternal;
        *message = "idempotency lookup failed";
        return false;
    }
    if (prior == MailLookup::kHit) {
        std::string mismatch;
        if (!DeliverPayloadMatches(existing, req, cat, &mismatch)) {
            *error_code = mismatch == "load attachments failed" ? mail::err::kInternal
                                                                : mail::err::kIdempotencyConflict;
            *message = mismatch;
            LOG_ERROR << "MailDeliver IDEMPOTENCY_CONFLICT source=" << req.source_system
                      << " key=" << req.business_key << " receiver=" << req.receiver_id;
            return false;
        }
        *mail_id = existing.mail_id;
        *error_code = mail::err::kOk;
        *message = "idempotent hit";
        return true;
    }

    if (!EnsureCapacityForDeliver(req.receiver_id, error_code, message))
        return false;

    const auto &cfg = MailConfig::Instance().Values();
    const int64_t now = NowUtc();
    mail::MailInstanceRow row;
    row.owner_scope = "ROLE";
    row.receiver_id = req.receiver_id;
    row.sender_type = req.sender_type.empty() ? "SYSTEM" : req.sender_type;
    row.sender_id = req.sender_id;
    row.source_system = req.source_system;
    row.business_key = req.business_key;
    row.template_id = req.template_id;
    row.template_version = req.template_version > 0 ? req.template_version : 1;
    row.category = mail::ToString(cat);
    row.priority = req.priority;
    row.sender_name_snapshot = req.sender_name.empty() ? "System" : req.sender_name;
    row.title_snapshot = req.title;
    row.body_snapshot = req.body;
    row.read_state = "UNREAD";
    row.visible_state = "ACTIVE";
    row.has_attachment = !req.attachments.empty();
    row.attachment_state = req.attachments.empty() ? "NONE" : "UNCLAIMED";
    row.sent_at = req.send_at > 0 ? req.send_at : now;
    row.expire_at = req.expire_at > 0 ? req.expire_at
                                      : now + static_cast<int64_t>(cfg.default_expire_days) * 86400;
    row.row_version = 1;
    row.created_at = now;
    row.updated_at = now;

    IMailStore &mail_store_11 = MailStore::Instance();
    auto conn = mail_store_11.GetConnection();
    if (!conn) {
        *error_code = mail::err::kInternal;
        *message = "no db connection";
        return false;
    }
    IMailStore &mail_store_10 = MailStore::Instance();
    if (!mail_store_10.Begin(conn.get())) {
        *error_code = mail::err::kInternal;
        *message = "begin failed";
        return false;
    }
    bool dup = false;
    uint64_t id = 0;
    IMailStore &mail_store_9 = MailStore::Instance();
    if (!mail_store_9.InsertMail(conn.get(), row, &id, &dup)) {
        IMailStore &mail_store_8 = MailStore::Instance();
        mail_store_8.Rollback(conn.get());
        if (dup) {
            IMailStore &mail_store_7 = MailStore::Instance();
            const MailLookup again = mail_store_7.FindByBusinessKey(
                req.source_system, req.business_key, req.receiver_id, &existing);
            if (again == MailLookup::kError) {
                *error_code = mail::err::kInternal;
                *message = "idempotency lookup failed";
                return false;
            }
            if (again == MailLookup::kHit) {
                std::string mismatch;
                if (!DeliverPayloadMatches(existing, req, cat, &mismatch)) {
                    *error_code = mismatch == "load attachments failed"
                                      ? mail::err::kInternal
                                      : mail::err::kIdempotencyConflict;
                    *message = mismatch;
                    return false;
                }
                *mail_id = existing.mail_id;
                *error_code = mail::err::kOk;
                *message = "idempotent hit";
                return true;
            }
            *error_code = mail::err::kIdempotencyConflict;
            *message = "duplicate key";
            return false;
        }
        *error_code = mail::err::kInternal;
        *message = "insert mail failed";
        return false;
    }
    int slot = 0;
    for (const auto &a : req.attachments) {
        mail::MailAttachmentRow ar;
        ar.mail_id = id;
        ar.slot_index = slot++;
        ar.asset_type = a.asset_type;
        ar.asset_id = a.asset_id;
        ar.count = a.count;
        ar.bind_type = a.bind_type.empty() ? "NONE" : a.bind_type;
        ar.payload = a.payload;
        ar.claim_state = "UNCLAIMED";
        ar.created_at = now;
        ar.updated_at = now;
        IMailStore &mail_store_6 = MailStore::Instance();
        if (!mail_store_6.InsertAttachment(conn.get(), ar)) {
            IMailStore &mail_store_5 = MailStore::Instance();
            mail_store_5.Rollback(conn.get());
            *error_code = mail::err::kInternal;
            *message = "insert attachment failed";
            return false;
        }
    }
    MailOpLogRow op;
    op.mail_id = id;
    op.actor_id = 0;
    op.operation_type = "DELIVER";
    op.idempotency_key = "deliver:" + req.source_system + ":" + req.business_key + ":" +
                         std::to_string(req.receiver_id);
    op.before_state = "{}";
    op.after_state = "{\"mail_id\":" + std::to_string(id) + "}";
    op.result_code = mail::err::kOk;
    op.trace_id = req.trace_id;
    op.created_at = now;
    IMailStore &mail_store_4 = MailStore::Instance();
    if (!mail_store_4.InsertOpLog(conn.get(), op)) {
        // 投递日志失败不阻断（唯一键冲突视为并发投递）
        LOG_WARN << "MailDeliver: op log insert failed mail_id=" << id;
    }
    IMailStore &mail_store_3 = MailStore::Instance();
    if (!mail_store_3.Commit(conn.get())) {
        IMailStore &mail_store_2 = MailStore::Instance();
        mail_store_2.Rollback(conn.get());
        *error_code = mail::err::kInternal;
        *message = "commit failed";
        return false;
    }
    *mail_id = id;
    *error_code = mail::err::kOk;
    *message = "delivered";
    BumpVersion(req.receiver_id);
    return true;
}

int MailService::ScanExpire(int limit) {
    if (!ready_ && !Init())
        return 0;
    int n = 0;
    IMailStore &mail_store_1 = MailStore::Instance();
    mail_store_1.MarkExpiredBatch(NowUtc(), limit, &n);
    return n;
}
