#pragma once

/**
 * @file MailServiceInternal.h
 * @brief MailService*.cpp 共用的原匿名命名空间辅助函数。
 *
 * 仅供 game/MailService*.cpp 包含。
 */

#include "MailService.h"
#include "MailStore.h"

#include <string>

namespace mail_service_internal {

constexpr int64_t kInventorySoftCap = 999999;

bool DeliverPayloadMatches(const mail::MailInstanceRow &existing, const mail::DeliverRequest &req,
                           mail::Category cat, std::string *error);
bool ReplayOpOrConflict(const MailOpLogRow &existed, uint64_t actor, uint64_t mail_id,
                        const char *op, std::string *error_code, std::string *message);
bool PayloadNeedsManualClaim(const std::vector<mail::MailAttachmentRow> &atts);
void FillManualClaimSkip(uint64_t mail_id, game::MailClaimResult *result);
void FillClaimReceipt(const GameDbMailClaimResult &db, game::MailClaimResult *result);
bool FillDetailReceipt(uint64_t player_id, const mail::MailInstanceRow &row,
                       game::MailDetail *detail);
std::string CanonicalMailIds(const google::protobuf::RepeatedField<uint64_t> &ids);
void FillBatchDeleteReplay(const std::string &after, game::MailBatchDeleteRsp *body);

}  // namespace mail_service_internal

using mail_service_internal::kInventorySoftCap;
using mail_service_internal::CanonicalMailIds;
using mail_service_internal::DeliverPayloadMatches;
using mail_service_internal::FillBatchDeleteReplay;
using mail_service_internal::FillClaimReceipt;
using mail_service_internal::FillDetailReceipt;
using mail_service_internal::FillManualClaimSkip;
using mail_service_internal::PayloadNeedsManualClaim;
using mail_service_internal::ReplayOpOrConflict;
