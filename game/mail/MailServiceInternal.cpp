/**
 * @file MailServiceInternal.cpp
 * @brief MailService 各翻译单元共用的辅助函数。从匿名命名空间原样搬出。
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

namespace mail_service_internal {

bool DeliverPayloadMatches(const mail::MailInstanceRow &existing, const mail::DeliverRequest &req,
                           mail::Category cat, std::string *error) {
    const std::string expect_name = req.sender_name.empty() ? "System" : req.sender_name;
    const std::string expect_sender_type = req.sender_type.empty() ? "SYSTEM" : req.sender_type;
    const int expect_template_version = req.template_version > 0 ? req.template_version : 1;
    if (existing.receiver_id != req.receiver_id || existing.title_snapshot != req.title ||
        existing.body_snapshot != req.body || existing.category != mail::ToString(cat) ||
        existing.sender_id != req.sender_id || existing.sender_type != expect_sender_type ||
        existing.sender_name_snapshot != expect_name || existing.template_id != req.template_id ||
        existing.template_version != expect_template_version || existing.priority != req.priority) {
        if (error)
            *error = "same business_key with different content";
        return false;
    }
    if (req.expire_at > 0 && existing.expire_at != req.expire_at) {
        if (error)
            *error = "same business_key with different expire_at";
        return false;
    }
    if (req.send_at > 0 && existing.sent_at != req.send_at) {
        if (error)
            *error = "same business_key with different send_at";
        return false;
    }
    std::vector<mail::MailAttachmentRow> stored;
    IMailStore &mail_store_2 = MailStore::Instance();
    if (!mail_store_2.LoadAttachments(existing.mail_id, &stored)) {
        if (error)
            *error = "load attachments failed";
        return false;
    }
    if (stored.size() != req.attachments.size()) {
        if (error)
            *error = "same business_key with different attachments";
        return false;
    }
    for (size_t i = 0; i < stored.size(); ++i) {
        const auto &got = stored[i];
        const auto &want = req.attachments[i];
        if (mail::AttachmentFingerprint(got.asset_type, got.asset_id, got.count, got.bind_type,
                                        got.payload) !=
            mail::AttachmentFingerprint(want.asset_type, want.asset_id, want.count, want.bind_type,
                                        want.payload)) {
            if (error)
                *error = "same business_key with different attachments";
            return false;
        }
    }
    return true;
}

bool ReplayOpOrConflict(const MailOpLogRow &existed, uint64_t actor, uint64_t mail_id,
                        const char *op, std::string *error_code, std::string *message) {
    if (!mail::OpIntentMatches(existed.actor_id, existed.mail_id, existed.operation_type, actor,
                               mail_id, op)) {
        if (error_code)
            *error_code = mail::err::kIdempotencyConflict;
        if (message)
            *message = "idempotency key reused";
        return false;
    }
    if (error_code)
        *error_code = existed.result_code;
    if (message)
        *message = "idempotent";
    return existed.result_code == mail::err::kOk;
}

bool PayloadNeedsManualClaim(const std::vector<mail::MailAttachmentRow> &atts) {
    for (const auto &a : atts) {
        if (a.payload.find("need_confirm") != std::string::npos ||
            a.payload.find("COD") != std::string::npos)
            return true;
    }
    return false;
}

void FillManualClaimSkip(uint64_t mail_id, game::MailClaimResult *result) {
    result->set_mail_id(mail_id);
    result->set_ok(false);
    result->set_error_code(mail::err::kInvalidState);
    result->set_message("manual confirm required");
}

void FillClaimReceipt(const GameDbMailClaimResult &db, game::MailClaimResult *result) {
    auto *receipt = result->mutable_receipt();
    std::string state = db.attachment_state;
    if (state == "CLAIMING")
        state = "IN_PROGRESS";
    else if (state.empty() || (state == "CLAIMED" && !db.receipt_verifiable))
        state = "UNKNOWN";
    receipt->set_claim_state(state);
    receipt->set_claim_tx_id(db.claim_tx_id);
    receipt->set_asset_version_at_claim(db.asset_version_at_claim);
    receipt->set_verifiable(db.receipt_verifiable);
    if (!db.receipt_verifiable)
        return;
    for (const auto &g : db.grants) {
        auto *item = receipt->add_grants();
        item->set_asset_id(g.asset_id);
        item->set_count(g.count);
    }
}

bool FillDetailReceipt(uint64_t player_id, const mail::MailInstanceRow &row,
                       game::MailDetail *detail) {
    auto *receipt = detail->mutable_receipt();
    if (row.attachment_state == "CLAIMED") {
        MailClaimReceiptData data;
            IMailStore &mail_store_1 = MailStore::Instance();
        const MailLookup src =
            mail_store_1.FindOriginalClaimReceipt(row.mail_id, player_id, &data);
        if (src == MailLookup::kError)
            return false;
        const bool verifiable = src == MailLookup::kHit && data.verifiable;
        receipt->set_claim_state(verifiable ? "CLAIMED" : "UNKNOWN");
        receipt->set_verifiable(verifiable);
        if (!verifiable)
            return true;
        receipt->set_claim_tx_id(data.claim_tx_id);
        receipt->set_asset_version_at_claim(data.asset_version_at_claim);
        for (const auto &g : data.grants) {
            auto *item = receipt->add_grants();
            item->set_asset_id(g.asset_id);
            item->set_count(g.count);
        }
        return true;
    }
    if (row.attachment_state == "CLAIMING")
        receipt->set_claim_state("IN_PROGRESS");
    else if (row.attachment_state == "UNCLAIMED")
        receipt->set_claim_state("UNCLAIMED");
    else
        receipt->set_claim_state(row.attachment_state.empty() ? "UNKNOWN" : row.attachment_state);
    receipt->set_verifiable(false);
    return true;
}

std::string CanonicalMailIds(const google::protobuf::RepeatedField<uint64_t> &ids) {
    std::set<uint64_t> uniq(ids.begin(), ids.end());
    std::string out;
    for (uint64_t id : uniq) {
        if (!out.empty())
            out.push_back(',');
        out += std::to_string(id);
    }
    return out;
}

void FillBatchDeleteReplay(const std::string &after, game::MailBatchDeleteRsp *body) {
    const std::string mark = ";failed=";
    const auto pos = after.find(mark);
    if (pos == std::string::npos)
        return;
    const std::string failed = after.substr(pos + mark.size());
    std::stringstream ss(failed);
    std::string item;
    while (std::getline(ss, item, ',')) {
        if (!item.empty())
            body->add_failed_mail_ids(std::strtoull(item.c_str(), nullptr, 10));
    }
    const auto okpos = after.find(";ok=");
    if (okpos != std::string::npos) {
        body->set_success_count(
            static_cast<uint32_t>(std::strtoul(after.c_str() + okpos + 4, nullptr, 10)));
    }
}

}  // namespace mail_service_internal
