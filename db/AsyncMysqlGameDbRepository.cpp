/**
 * @file AsyncMysqlGameDbRepository.cpp
 * @brief worker 执行邮件领取与 outbox 发布
 */

#include "AsyncMysqlGameDbRepository.h"

#include "Connection.h"
#include "ConnectionPool.h"
#include "GameDbAssetStore.h"
#include "GameDbOutbox.h"
#include "GameDbRepository.h"
#include "Logging.h"
#include "MailStore.h"
#include "MailTypes.h"
#include "NatsThinClient.h"

#include <chrono>
#include <cstdlib>
#include <future>
#include <map>
#include <sstream>

namespace {

int64_t NowUtc() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

void FillFail(GameDbMailClaimResult *r, const char *code, const char *msg) {
    r->ok = false;
    r->should_apply_memory = false;
    r->error_code = code;
    r->message = msg;
}

void CopyReceipt(GameDbMailClaimResult *result, const MailClaimReceiptData &receipt) {
    if (!result)
        return;
    result->grants.clear();
    result->claim_tx_id = receipt.claim_tx_id;
    result->asset_version_at_claim = receipt.asset_version_at_claim;
    result->receipt_verifiable = receipt.verifiable;
    result->asset_version = receipt.verifiable ? receipt.asset_version_at_claim : 0;
    if (!receipt.verifiable)
        return;
    for (const auto &g : receipt.grants) {
        GameDbGrantedItem item;
        item.asset_id = g.asset_id;
        item.count = g.count;
        result->grants.push_back(item);
    }
}

/** 幂等命中只认该邮件首次 OK 入账回执，不用玩家当前 asset_version。 */
void FillIdempotentAssetVersion(GameDbMailClaimResult *result, const MailOpLogRow &existed) {
    if (!result)
        return;
    result->asset_version = 0;
    result->asset_version_at_claim = 0;
    result->claim_tx_id.clear();
    result->receipt_verifiable = false;
    result->grants.clear();
    if (!(existed.result_code == mail::err::kOk ||
          existed.result_code == mail::err::kAlreadyClaimed))
        return;
    MailClaimReceiptData parsed;
        IMailStore &mail_store_45 = MailStore::Instance();
    if (existed.result_code == mail::err::kOk &&
        mail_store_45.ParseClaimAfterState(existed.after_state, &parsed) &&
        parsed.verifiable) {
        CopyReceipt(result, parsed);
        return;
    }
    MailClaimReceiptData original;
    IMailStore &mail_store_44 = MailStore::Instance();
    const MailLookup src = mail_store_44.FindOriginalClaimReceipt(
        existed.mail_id, existed.actor_id, &original);
    if (src == MailLookup::kError) {
        FillFail(result, mail::err::kInternal, "claim receipt lookup failed");
        result->idempotent_hit = false;
        result->should_apply_memory = false;
        return;
    }
    if (src == MailLookup::kHit && original.verifiable)
        CopyReceipt(result, original);
}

}  // namespace

AsyncMysqlGameDbRepository &AsyncMysqlGameDbRepository::Instance() {
    static AsyncMysqlGameDbRepository g;
    return g;
}

AsyncMysqlGameDbRepository::~AsyncMysqlGameDbRepository() { Stop(); }

void AsyncMysqlGameDbRepository::Start(int worker_count) {
    std::lock_guard<std::mutex> lk(life_mu_);
    if (started_)
        return;
    if (!ConnectionPool::getconnectionPool()->isInitialized()) {
        LOG_WARN << "GameDB: MySQL pool not ready, skip Start";
        return;
    }
    if (!GameDbOutbox::Instance().EnsureTable()) {
        LOG_WARN << "GameDB: outbox EnsureTable failed";
        return;
    }
    if (!GameDbAssetStore::Instance().EnsureTables()) {
        LOG_WARN << "GameDB: asset EnsureTables failed";
        return;
    }
    stop_ = false;
    if (worker_count < 1)
        worker_count = 1;
    for (int i = 0; i < worker_count; ++i)
        workers_.emplace_back([this] { WorkerLoop(); });
    publisher_ = std::thread([this] { PublisherLoop(); });
    started_ = true;
    GameDbRepository::Set(this);
    LOG_INFO << "GameDB: started workers=" << worker_count;
}

void AsyncMysqlGameDbRepository::Stop() {
    {
        std::lock_guard<std::mutex> lk(life_mu_);
        if (!started_)
            return;
        stop_ = true;
    }
    q_cv_.notify_all();
    pub_cv_.notify_all();
    for (auto &t : workers_) {
        if (t.joinable())
            t.join();
    }
    workers_.clear();
    if (publisher_.joinable())
        publisher_.join();
    {
        std::lock_guard<std::mutex> lk(life_mu_);
        started_ = false;
    }
    if (GameDbRepository::Get() == this)
        GameDbRepository::Set(nullptr);
    LOG_INFO << "GameDB: stopped";
}

void AsyncMysqlGameDbRepository::ClaimMailAttachmentsAsync(GameDbMailClaimRequest req,
                                                           MailClaimDone done) {
    if (!done)
        return;
    if (!started_) {
        GameDbMailClaimResult r;
        FillFail(&r, mail::err::kInternal, "gamedb not started");
        done(std::move(r));
        return;
    }
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        q_.push_back(Job{std::move(req), std::move(done)});
    }
    q_cv_.notify_one();
}

GameDbMailClaimResult AsyncMysqlGameDbRepository::ClaimMailAttachments(GameDbMailClaimRequest req) {
    auto prom = std::make_shared<std::promise<GameDbMailClaimResult>>();
    auto fut = prom->get_future();
    ClaimMailAttachmentsAsync(std::move(req),
                              [prom](GameDbMailClaimResult r) { prom->set_value(std::move(r)); });
    return fut.get();
}

void AsyncMysqlGameDbRepository::WorkerLoop() {
    while (true) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(q_mu_);
            q_cv_.wait(lk, [this] { return stop_ || !q_.empty(); });
            if (stop_ && q_.empty())
                return;
            job = std::move(q_.front());
            q_.pop_front();
        }
        GameDbMailClaimResult result = DoClaimMail(job.req);
        if (job.done)
            job.done(std::move(result));
    }
}

void AsyncMysqlGameDbRepository::PublisherLoop() {
    while (!stop_) {
        PublishBatch(100);
        std::unique_lock<std::mutex> lk(pub_mu_);
        pub_cv_.wait_for(lk, std::chrono::seconds(1), [this] { return stop_.load(); });
    }
}

void AsyncMysqlGameDbRepository::SetNatsUrl(std::string url) {
    NatsThinClient::Instance().SetUrl(std::move(url));
}

void AsyncMysqlGameDbRepository::PublishBatch(int limit) {
    std::vector<GameDbOutboxRow> rows;
    if (!GameDbOutbox::Instance().ClaimUnpublished(limit, &rows))
        return;
    const int64_t now = NowUtc();
    for (const auto &r : rows) {
        LOG_INFO << "GameDB outbox publish id=" << r.id << " type=" << r.event_type
                 << " aggregate=" << r.aggregate_type << "/" << r.aggregate_id
                 << " idem=" << r.idempotency_key;
        bool published = true;
        if (NatsThinClient::Instance().enabled()) {
            const std::string subject = "gamedb." + r.event_type;
            published = NatsThinClient::Instance().Publish(subject, r.payload);
            if (!published) {
                LOG_WARN << "GameDB outbox NATS publish failed id=" << r.id << " release claim";
                GameDbOutbox::Instance().ReleaseClaim(r.id);
                continue;
            }
        }
        if (published)
            GameDbOutbox::Instance().MarkPublished(r.id, now);
    }
}

int AsyncMysqlGameDbRepository::PublishOnceForTest(int limit) {
    std::vector<GameDbOutboxRow> rows;
    if (!GameDbOutbox::Instance().ClaimUnpublished(limit, &rows))
        return -1;
    const int64_t now = NowUtc();
    int n = 0;
    for (const auto &r : rows) {
        if (GameDbOutbox::Instance().MarkPublished(r.id, now))
            ++n;
        else
            GameDbOutbox::Instance().ReleaseClaim(r.id);
    }
    return n;
}

GameDbMailClaimResult AsyncMysqlGameDbRepository::DoClaimMail(const GameDbMailClaimRequest &req) {
    GameDbMailClaimResult result;
    result.ok = false;
    result.should_apply_memory = false;

    if (req.idempotency_key.empty()) {
        FillFail(&result, mail::err::kInvalidArgument, "idempotency_key required");
        return result;
    }

    auto replay_claim = [&](const MailOpLogRow &row) {
        if (!mail::OpIntentMatches(row.actor_id, row.mail_id, row.operation_type, req.player_id,
                                   req.mail_id, "CLAIM")) {
            FillFail(&result, mail::err::kIdempotencyConflict, "idempotency key reused");
            result.idempotent_hit = false;
            result.should_apply_memory = false;
            return;
        }
        result.idempotent_hit = true;
        result.ok =
            (row.result_code == mail::err::kOk || row.result_code == mail::err::kAlreadyClaimed);
        result.error_code = row.result_code;
        result.message = "idempotent";
        result.attachment_state = result.ok ? "CLAIMED" : "";
        result.should_apply_memory = false;
        FillIdempotentAssetVersion(&result, row);
    };

    MailOpLogRow existed;
        IMailStore &mail_store_43 = MailStore::Instance();
    const MailLookup prior =
        mail_store_43.FindOpByIdempotency(req.idempotency_key, &existed);
    if (prior == MailLookup::kError) {
        FillFail(&result, mail::err::kInternal, "idempotency lookup failed");
        result.should_apply_memory = false;
        return result;
    }
    if (prior == MailLookup::kHit) {
        replay_claim(existed);
        return result;
    }

    IMailStore &mail_store_42 = MailStore::Instance();
    auto conn = mail_store_42.GetConnection();
    if (!conn) {
        FillFail(&result, mail::err::kInternal, "db");
        return result;
    }
    const int64_t now = NowUtc();
    IMailStore &mail_store_41 = MailStore::Instance();
    if (!mail_store_41.Begin(conn.get())) {
        FillFail(&result, mail::err::kInternal, "begin");
        return result;
    }

    mail::MailInstanceRow row;
        IMailStore &mail_store_40 = MailStore::Instance();
    const MailLookup locked =
        mail_store_40.LookupMailForUpdate(conn.get(), req.mail_id, &row);
    if (locked != MailLookup::kHit) {
        IMailStore &mail_store_39 = MailStore::Instance();
        mail_store_39.Rollback(conn.get());
        FillFail(&result,
                 locked == MailLookup::kError ? mail::err::kInternal : mail::err::kMailNotFound,
                 locked == MailLookup::kError ? "mail lookup failed" : "not found");
        return result;
    }
    result.mail_row_version = row.row_version;

    if (row.receiver_id != req.player_id) {
        IMailStore &mail_store_38 = MailStore::Instance();
        mail_store_38.Rollback(conn.get());
        FillFail(&result, mail::err::kPermissionDenied, "denied");
        return result;
    }
    if (!mail::PreserveAttachmentOnExpire(row.attachment_state) &&
        (mail::IsExpiredAt(row.expire_at, now) || row.visible_state == "EXPIRED")) {
        row.visible_state = "EXPIRED";
        row.updated_at = now;
        row.row_version += 1;
        IMailStore &mail_store_37 = MailStore::Instance();
        mail_store_37.UpdateMailRow(conn.get(), row);
        IMailStore &mail_store_36 = MailStore::Instance();
        mail_store_36.Commit(conn.get());
        FillFail(&result, mail::err::kMailExpired, "expired");
        result.mail_row_version = row.row_version;
        return result;
    }
    if (row.visible_state == "REVOKED") {
        IMailStore &mail_store_35 = MailStore::Instance();
        mail_store_35.Rollback(conn.get());
        FillFail(&result, mail::err::kMailRevoked, "revoked");
        return result;
    }
    if (row.visible_state != "ACTIVE" &&
        !(row.visible_state == "EXPIRED" &&
          mail::PreserveAttachmentOnExpire(row.attachment_state))) {
        IMailStore &mail_store_34 = MailStore::Instance();
        mail_store_34.Rollback(conn.get());
        FillFail(&result, mail::err::kInvalidState, "not active");
        return result;
    }
    if (row.attachment_state == "CLAIMED") {
        // 已领取：回执只复制首次 OK 入账，不用当前背包版本冒充。
        MailClaimReceiptData original;
            IMailStore &mail_store_33 = MailStore::Instance();
        const MailLookup src =
            mail_store_33.FindOriginalClaimReceipt(req.mail_id, req.player_id, &original);
        if (src == MailLookup::kError) {
            IMailStore &mail_store_32 = MailStore::Instance();
            mail_store_32.Rollback(conn.get());
            FillFail(&result, mail::err::kInternal, "claim receipt lookup failed");
            return result;
        }
        MailOpLogRow op;
        op.mail_id = req.mail_id;
        op.actor_id = req.player_id;
        op.operation_type = "CLAIM";
        op.idempotency_key = req.idempotency_key;
        op.before_state = "{\"attachment\":\"CLAIMED\"}";
        if (src == MailLookup::kHit && original.verifiable) {
            IMailStore &mail_store_31 = MailStore::Instance();
            op.after_state = mail_store_31.FormatClaimAfterState(
                original.claim_tx_id, row.row_version, original.asset_version_at_claim,
                original.grants);
        } else {
            op.after_state = "{\"attachment\":\"CLAIMED\",\"verifiable\":false}";
        }
        op.result_code = mail::err::kAlreadyClaimed;
        op.trace_id = req.trace_id;
        op.created_at = now;
        IMailStore &mail_store_30 = MailStore::Instance();
        const bool logged = mail_store_30.InsertOpLog(conn.get(), op);
        if (logged) {
            IMailStore &mail_store_29 = MailStore::Instance();
            if (!mail_store_29.Commit(conn.get())) {
                IMailStore &mail_store_28 = MailStore::Instance();
                mail_store_28.Rollback(conn.get());
                FillFail(&result, mail::err::kInternal, "already-claimed commit");
                return result;
            }
            result.ok = true;
            result.error_code = mail::err::kAlreadyClaimed;
            result.message = "already claimed";
            result.attachment_state = "CLAIMED";
            result.mail_row_version = row.row_version;
            if (src == MailLookup::kHit && original.verifiable)
                CopyReceipt(&result, original);
            return result;
        }
        IMailStore &mail_store_27 = MailStore::Instance();
        mail_store_27.Rollback(conn.get());
            IMailStore &mail_store_26 = MailStore::Instance();
        const MailLookup again =
            mail_store_26.FindOpByIdempotency(req.idempotency_key, &existed);
        if (again == MailLookup::kError) {
            FillFail(&result, mail::err::kInternal, "idempotency lookup failed");
            result.should_apply_memory = false;
            return result;
        }
        if (again == MailLookup::kHit) {
            replay_claim(existed);
            return result;
        }
        // 他线程已领完但本 key 未落日志：仍视为已领取成功（资产只入账一次）
        result.ok = true;
        result.error_code = mail::err::kAlreadyClaimed;
        result.message = "already claimed";
        result.attachment_state = "CLAIMED";
        result.mail_row_version = row.row_version;
        if (src == MailLookup::kHit && original.verifiable)
            CopyReceipt(&result, original);
        return result;
    }
    if (row.attachment_state == "CLAIMING") {
        IMailStore &mail_store_25 = MailStore::Instance();
        mail_store_25.Rollback(conn.get());
        FillFail(&result, mail::err::kClaimInProgress, "claiming");
        return result;
    }
    if (row.attachment_state != "UNCLAIMED") {
        IMailStore &mail_store_24 = MailStore::Instance();
        mail_store_24.Rollback(conn.get());
        FillFail(&result, mail::err::kInvalidAttachment, "no claimable attachment");
        return result;
    }
    if (!mail::CanTransitAttachment(mail::AttachmentState::kUnclaimed,
                                    mail::AttachmentState::kClaiming)) {
        IMailStore &mail_store_23 = MailStore::Instance();
        mail_store_23.Rollback(conn.get());
        FillFail(&result, mail::err::kInvalidState, "illegal transition");
        return result;
    }

    const int64_t version_before = row.row_version;
    row.attachment_state = "CLAIMING";
    row.updated_at = now;
    row.row_version += 1;
    IMailStore &mail_store_22 = MailStore::Instance();
        IMailStore &mail_store_21 = MailStore::Instance();
    if (!mail_store_22.UpdateMailRow(conn.get(), row) ||
        !mail_store_21.UpdateAttachmentsClaimState(conn.get(), req.mail_id, "CLAIMING")) {
        IMailStore &mail_store_20 = MailStore::Instance();
        mail_store_20.Rollback(conn.get());
        FillFail(&result, mail::err::kInternal, "mark claiming failed");
        return result;
    }

    std::vector<mail::MailAttachmentRow> atts;
    IMailStore &mail_store_19 = MailStore::Instance();
    if (!mail_store_19.LoadAttachmentsForUpdate(conn.get(), req.mail_id, &atts)) {
        IMailStore &mail_store_18 = MailStore::Instance();
        mail_store_18.Rollback(conn.get());
        FillFail(&result, mail::err::kInternal, "attachment lookup failed");
        return result;
    }
    if (atts.empty()) {
        IMailStore &mail_store_17 = MailStore::Instance();
        mail_store_17.Rollback(conn.get());
        FillFail(&result, mail::err::kInvalidAttachment, "attachments missing");
        return result;
    }

    std::map<uint32_t, uint32_t> grant_map;
    std::vector<GameDbGrantedItem> grants;
    for (const auto &a : atts) {
        if (a.asset_type != "ITEM" || a.asset_id == 0 || a.count == 0) {
            IMailStore &mail_store_16 = MailStore::Instance();
            mail_store_16.Rollback(conn.get());
            FillFail(&result, mail::err::kInvalidAttachment, "invalid asset");
            return result;
        }
        if (a.asset_id > 0xFFFFFFFFu) {
            IMailStore &mail_store_15 = MailStore::Instance();
            mail_store_15.Rollback(conn.get());
            FillFail(&result, mail::err::kInvalidAttachment, "asset_id too large");
            return result;
        }
        const uint32_t item_id = static_cast<uint32_t>(a.asset_id);
        const uint32_t add = a.count;
        const uint64_t sum = static_cast<uint64_t>(grant_map[item_id]) + add;
        if (sum > 0xFFFFFFFFu) {
            IMailStore &mail_store_14 = MailStore::Instance();
            mail_store_14.Rollback(conn.get());
            FillFail(&result, mail::err::kInvalidAttachment, "count overflow");
            return result;
        }
        grant_map[item_id] = static_cast<uint32_t>(sum);
        GameDbGrantedItem g;
        g.asset_id = a.asset_id;
        g.count = add;
        grants.push_back(g);
    }

    std::ostringstream tx;
    tx << "mail:" << req.mail_id << ":" << now;
    const std::string asset_tx = tx.str();
    // 正式背包：与邮件 CLAIMED / op log / outbox 同一 MySQL 事务
    uint64_t new_asset_ver = 0;
    std::string asset_err, asset_msg;
    if (!GameDbAssetStore::Instance().GrantItemsOnConnection(
            conn.get(), req.player_id, 0, grant_map, req.inventory_soft_cap, &new_asset_ver,
            &asset_err, &asset_msg)) {
        IMailStore &mail_store_13 = MailStore::Instance();
        mail_store_13.Rollback(conn.get());
        if (asset_err == mail::err::kInventoryFull)
            FillFail(&result, mail::err::kInventoryFull, asset_msg.c_str());
        else
            FillFail(&result, mail::err::kAssetTransactionFailed,
                     asset_msg.empty() ? "asset grant failed" : asset_msg.c_str());
        return result;
    }

    row.attachment_state = "CLAIMED";
    if (row.read_state != "READ") {
        row.read_state = "READ";
        row.read_at = now;
    }
    row.updated_at = now;
    row.row_version += 1;
    IMailStore &mail_store_12 = MailStore::Instance();
        IMailStore &mail_store_11 = MailStore::Instance();
    if (!mail_store_12.UpdateMailRow(conn.get(), row) ||
        !mail_store_11.UpdateAttachmentsClaimed(conn.get(), req.mail_id, asset_tx, now)) {
        IMailStore &mail_store_10 = MailStore::Instance();
        mail_store_10.Rollback(conn.get());
        FillFail(&result, mail::err::kInternal, "finalize claim failed");
        return result;
    }

    MailOpLogRow op;
    op.mail_id = req.mail_id;
    op.actor_id = req.player_id;
    op.operation_type = "CLAIM";
    op.idempotency_key = req.idempotency_key;
    op.before_state =
        "{\"attachment\":\"UNCLAIMED\",\"row_version\":" + std::to_string(version_before) + "}";
    std::vector<MailReceiptGrant> receipt_grants;
    receipt_grants.reserve(grants.size());
    for (const auto &g : grants) {
        MailReceiptGrant item;
        item.asset_id = g.asset_id;
        item.count = g.count;
        receipt_grants.push_back(item);
    }
    IMailStore &mail_store_9 = MailStore::Instance();
    op.after_state = mail_store_9.FormatClaimAfterState(asset_tx, row.row_version,
                                                                 new_asset_ver, receipt_grants);
    op.result_code = mail::err::kOk;
    op.trace_id = req.trace_id;
    op.created_at = now;
    IMailStore &mail_store_8 = MailStore::Instance();
    if (!mail_store_8.InsertOpLog(conn.get(), op)) {
        IMailStore &mail_store_7 = MailStore::Instance();
        mail_store_7.Rollback(conn.get());
            IMailStore &mail_store_6 = MailStore::Instance();
        const MailLookup again =
            mail_store_6.FindOpByIdempotency(req.idempotency_key, &existed);
        if (again == MailLookup::kError) {
            FillFail(&result, mail::err::kInternal, "idempotency lookup failed");
            result.should_apply_memory = false;
            return result;
        }
        if (again == MailLookup::kHit) {
            replay_claim(existed);
            return result;
        }
        FillFail(&result, mail::err::kInternal, "op log failed");
        return result;
    }

    std::ostringstream payload;
    payload << "{\"mail_id\":" << req.mail_id << ",\"player_id\":" << req.player_id << ",\"tx\":\""
            << asset_tx << "\",\"grants\":[";
    for (size_t i = 0; i < grants.size(); ++i) {
        if (i)
            payload << ",";
        payload << "{\"asset_id\":" << grants[i].asset_id << ",\"count\":" << grants[i].count
                << "}";
    }
    payload << "]}";
    if (!GameDbOutbox::Instance().InsertOnConnection(conn.get(), "mail.claimed", "mail",
                                                     std::to_string(req.mail_id),
                                                     req.idempotency_key, payload.str(), now)) {
        IMailStore &mail_store_5 = MailStore::Instance();
        mail_store_5.Rollback(conn.get());
            IMailStore &mail_store_4 = MailStore::Instance();
        const MailLookup again =
            mail_store_4.FindOpByIdempotency(req.idempotency_key, &existed);
        if (again == MailLookup::kError) {
            FillFail(&result, mail::err::kInternal, "idempotency lookup failed");
            result.should_apply_memory = false;
            return result;
        }
        if (again == MailLookup::kHit) {
            replay_claim(existed);
            return result;
        }
        FillFail(&result, mail::err::kInternal, "outbox insert failed");
        return result;
    }

    IMailStore &mail_store_3 = MailStore::Instance();
    if (!mail_store_3.Commit(conn.get())) {
        IMailStore &mail_store_2 = MailStore::Instance();
        mail_store_2.Rollback(conn.get());
        // UNKNOWN_RESULT：按幂等键查询最终结果，不得武断失败
            IMailStore &mail_store_1 = MailStore::Instance();
        const MailLookup again =
            mail_store_1.FindOpByIdempotency(req.idempotency_key, &existed);
        if (again == MailLookup::kError) {
            FillFail(&result, mail::err::kInternal, "idempotency lookup failed");
            result.should_apply_memory = false;
            return result;
        }
        if (again == MailLookup::kHit) {
            replay_claim(existed);
            if (result.idempotent_hit)
                result.message = "idempotent_after_commit_unknown";
            return result;
        }
        FillFail(&result, mail::err::kInternal, "commit failed");
        return result;
    }

    result.ok = true;
    result.error_code = mail::err::kOk;
    result.message = "claimed";
    result.attachment_state = "CLAIMED";
    result.mail_row_version = row.row_version;
    result.grants = std::move(grants);
    result.should_apply_memory = true;
    result.idempotent_hit = false;
    result.asset_version = new_asset_ver;
    result.claim_tx_id = asset_tx;
    result.asset_version_at_claim = new_asset_ver;
    result.receipt_verifiable = true;
    return result;
}
