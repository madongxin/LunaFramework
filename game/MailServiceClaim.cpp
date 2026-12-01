/**
 * @file MailServiceClaim.cpp
 * @brief 领取与批量领取。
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

bool MailService::ClaimOne(uint64_t player_id, uint64_t mail_id, const std::string &idempotency_key,
                           const std::string &trace_id, game::MailClaimResult *result) {
    result->set_mail_id(mail_id);
    result->set_ok(false);
    if (idempotency_key.empty()) {
        result->set_error_code(mail::err::kInvalidArgument);
        result->set_message("idempotency_key required");
        return false;
    }
    auto *repo = GameDbRepository::Get();
    if (!repo) {
        result->set_error_code(mail::err::kInternal);
        result->set_message("gamedb unavailable");
        return false;
    }
    IGameLogic &game_logic_7 = GameLogic::Instance();
    if (!game_logic_7.EnsureAssetsSynced(player_id)) {
        result->set_error_code(mail::err::kStateSyncRequired);
        result->set_message("asset memory sync required");
        return false;
    }

    GameDbMailClaimRequest db_req;
    db_req.player_id = player_id;
    db_req.mail_id = mail_id;
    db_req.idempotency_key = idempotency_key;
    db_req.trace_id = trace_id;
    db_req.inventory_soft_cap = kInventorySoftCap;
    IGameLogic &game_logic_6 = GameLogic::Instance();
    game_logic_6.CopyInventory(player_id, &db_req.bag_snapshot);

    // 非玩家串行路径（MailBrpc/单测）：同步接口，禁止 promise+future.get
    GameDbMailClaimResult db_rsp = repo->ClaimMailAttachments(std::move(db_req));

    result->set_ok(db_rsp.ok);
    result->set_error_code(db_rsp.error_code);
    result->set_message(db_rsp.message);
    result->set_attachment_state(db_rsp.attachment_state);
    FillClaimReceipt(db_rsp, result);
    if (!ApplyClaimMemory(player_id, db_rsp)) {
        result->set_ok(false);
        result->set_error_code(mail::err::kStateSyncRequired);
        result->set_message("asset memory sync required");
        return false;
    }
    return db_rsp.ok;
}

/** DB 提交后写内存奖励；失败需 STATE_SYNC_REQUIRED。 */
bool MailService::ApplyClaimMemory(uint64_t player_id, const GameDbMailClaimResult &db_rsp) {
    if (!db_rsp.ok)
        return true;
    bool aligned = false;
    if (db_rsp.should_apply_memory) {
        if (db_rsp.asset_version != 0) {
            IGameLogic &game_logic_5 = GameLogic::Instance();
            aligned = game_logic_5.ApplyItemRewardsWithVersion(player_id, db_rsp.grants,
                                                                        db_rsp.asset_version);
        } else {
            aligned = true;
            for (const auto &g : db_rsp.grants) {
                IGameLogic &game_logic_4 = GameLogic::Instance();
                if (!game_logic_4.ApplyItemReward(
                        player_id, static_cast<uint32_t>(g.asset_id), g.count))
                    aligned = false;
            }
        }
    } else {
        IGameLogic &game_logic_3 = GameLogic::Instance();
        aligned = game_logic_3.ReloadAuthoritativeAssets(player_id);
    }
    if (!aligned)
        return false;
    BumpVersion(player_id);
    return true;
}

/** 启动异步 GameDB claim；done 在玩家串行队列回调。 */
bool MailService::BeginHandleMailClaimAsync(const game::MailClaimReq &req, game::GameResponse *rsp,
                                            std::function<void(game::GameResponse)> done) {
    if (!rsp || !done)
        return false;
    auto *body = rsp->mutable_mail_claim();
    body->set_server_time_utc(NowUtc());
    auto fail_sync = [&](const std::string &code, const std::string &msg) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(code);
        body->set_message(msg);
        rsp->set_message(msg);
    };
    if (!ready_ && !Init()) {
        fail_sync(mail::err::kInternal, "mail not ready");
        return false;
    }
    if (req.idempotency_key().empty()) {
        fail_sync(mail::err::kInvalidArgument, "idempotency_key required");
        return false;
    }
    auto *repo = GameDbRepository::Get();
    if (!repo) {
        fail_sync(mail::err::kInternal, "gamedb unavailable");
        return false;
    }

    GameDbMailClaimRequest db_req;
    db_req.player_id = req.player_id();
    db_req.mail_id = req.mail_id();
    db_req.idempotency_key = req.idempotency_key();
    db_req.trace_id = req.trace_id();
    db_req.inventory_soft_cap = kInventorySoftCap;
    IGameLogic &game_logic_2 = GameLogic::Instance();
    game_logic_2.CopyInventory(req.player_id(), &db_req.bag_snapshot);

    const uint64_t player_id = req.player_id();
    const uint64_t mail_id = req.mail_id();
    repo->ClaimMailAttachmentsAsync(std::move(db_req), [player_id, mail_id, done = std::move(done)](
                                                           GameDbMailClaimResult db_rsp) {
        auto apply = std::make_shared<std::function<void()>>();
        *apply = [player_id, mail_id, db_rsp = std::move(db_rsp),
                  done = std::move(done)]() mutable {
            const bool mem_ok = MailService::Instance().ApplyClaimMemory(player_id, db_rsp);
            game::GameResponse out;
            auto *body = out.mutable_mail_claim();
            using namespace std::chrono;
            body->set_server_time_utc(
                duration_cast<seconds>(system_clock::now().time_since_epoch()).count());
            game::MailClaimResult result;
            result.set_mail_id(mail_id);
            const bool ok = db_rsp.ok && mem_ok;
            if (db_rsp.ok && !mem_ok) {
                result.set_ok(false);
                result.set_error_code(mail::err::kStateSyncRequired);
                result.set_message("asset memory sync required");
            } else {
                result.set_ok(db_rsp.ok);
                result.set_error_code(db_rsp.error_code);
                result.set_message(db_rsp.message);
            }
            result.set_attachment_state(db_rsp.attachment_state);
            FillClaimReceipt(db_rsp, &result);
            *body->mutable_result() = result;
            body->set_ok(ok);
            body->set_error_code(result.error_code());
            body->set_message(result.message());
            body->set_mailbox_version(MailService::Instance().MailboxVersion(player_id));
            out.set_ok(ok);
            out.set_message(result.message());
            done(std::move(out));
        };
        if (!PlayerSerialQueue::Instance().CompleteAsyncInFlight(player_id,
                                                                 [apply]() { (*apply)(); })) {
            // STOPPED：不改玩家状态；brpc done 恰好一次
            game::GameResponse out;
            auto *body = out.mutable_mail_claim();
            using namespace std::chrono;
            body->set_server_time_utc(
                duration_cast<seconds>(system_clock::now().time_since_epoch()).count());
            body->set_ok(false);
            body->set_error_code(mail::err::kServerStopping);
            body->set_message("server stopping");
            out.set_ok(false);
            out.set_message("server stopping");
            done(std::move(out));
        }
    });
    return true;
}

bool MailService::BeginHandleMailBatchClaimAsync(const game::MailBatchClaimReq &req,
                                                 game::GameResponse *rsp,
                                                 std::function<void(game::GameResponse)> done) {
    if (!rsp || !done)
        return false;
    auto *body = rsp->mutable_mail_batch_claim();
    body->set_server_time_utc(NowUtc());
    auto fail_sync = [&](const std::string &code, const std::string &msg) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(code);
        body->set_message(msg);
        rsp->set_message(msg);
    };
    if (!ready_ && !Init()) {
        fail_sync(mail::err::kInternal, "mail not ready");
        return false;
    }
    const auto &cfg = MailConfig::Instance().Values();
    if (req.mail_ids_size() == 0 || req.mail_ids_size() > cfg.batch_op_max) {
        fail_sync(mail::err::kInvalidArgument, "mail_ids size invalid");
        return false;
    }
    auto *repo = GameDbRepository::Get();
    if (!repo) {
        fail_sync(mail::err::kInternal, "gamedb unavailable");
        return false;
    }

    struct BatchState {
        uint64_t player_id = 0;
        std::string trace_id;
        std::string key_prefix;
        std::vector<uint64_t> mail_ids;
        size_t index = 0;
        std::vector<game::MailClaimResult> results;
        std::function<void(game::GameResponse)> done;
    };
    auto st = std::make_shared<BatchState>();
    st->player_id = req.player_id();
    st->trace_id = req.trace_id();
    st->key_prefix =
        req.idempotency_key_prefix().empty() ? "batch_claim" : req.idempotency_key_prefix();
    st->done = std::move(done);

    std::vector<std::pair<int64_t, uint64_t>> order;
    for (int i = 0; i < req.mail_ids_size(); ++i) {
        mail::MailInstanceRow row;
        IMailStore &mail_store_4 = MailStore::Instance();
        const MailLookup loaded = mail_store_4.LookupMail(req.mail_ids(i), &row);
        if (loaded != MailLookup::kHit || row.receiver_id != req.player_id()) {
            game::MailClaimResult denied;
            denied.set_mail_id(req.mail_ids(i));
            denied.set_ok(false);
            if (loaded == MailLookup::kError) {
                denied.set_error_code(mail::err::kInternal);
                denied.set_message("mail lookup failed");
            } else if (loaded == MailLookup::kMiss) {
                denied.set_error_code(mail::err::kMailNotFound);
                denied.set_message("not found");
            } else {
                denied.set_error_code(mail::err::kPermissionDenied);
                denied.set_message("permission denied");
            }
            st->results.push_back(denied);
            continue;
        }
        std::vector<mail::MailAttachmentRow> atts;
        IMailStore &mail_store_3 = MailStore::Instance();
        if (!mail_store_3.LoadAttachments(row.mail_id, &atts)) {
            game::MailClaimResult denied;
            denied.set_mail_id(row.mail_id);
            denied.set_ok(false);
            denied.set_error_code(mail::err::kInternal);
            denied.set_message("attachment lookup failed");
            st->results.push_back(denied);
            continue;
        }
        if (PayloadNeedsManualClaim(atts)) {
            game::MailClaimResult skipped;
            FillManualClaimSkip(row.mail_id, &skipped);
            st->results.push_back(skipped);
            continue;
        }
        order.push_back({row.expire_at, row.mail_id});
    }
    std::sort(order.begin(), order.end());
    for (const auto &p : order)
        st->mail_ids.push_back(p.second);

    auto finish = [](const std::shared_ptr<BatchState> &s) {
        game::GameResponse out;
        auto *b = out.mutable_mail_batch_claim();
        using namespace std::chrono;
        b->set_server_time_utc(
            duration_cast<seconds>(system_clock::now().time_since_epoch()).count());
        int ok_n = 0;
        for (const auto &r : s->results) {
            if (r.ok())
                ++ok_n;
            *b->add_results() = r;
        }
        b->set_ok(ok_n > 0);
        b->set_error_code(mail::err::kOk);
        b->set_message("batch done");
        b->set_mailbox_version(MailService::Instance().MailboxVersion(s->player_id));
        out.set_ok(true);
        out.set_message("batch done");
        s->done(std::move(out));
    };

    auto start_next = std::make_shared<std::function<void()>>();
    *start_next = [st, start_next, finish, repo]() {
        if (st->index >= st->mail_ids.size()) {
            if (!PlayerSerialQueue::Instance().CompleteAsyncInFlight(
                    st->player_id, [st, finish]() { finish(st); })) {
                game::GameResponse out;
                auto *b = out.mutable_mail_batch_claim();
                using namespace std::chrono;
                b->set_server_time_utc(
                    duration_cast<seconds>(system_clock::now().time_since_epoch()).count());
                b->set_ok(false);
                b->set_error_code(mail::err::kServerStopping);
                b->set_message("server stopping");
                out.set_ok(false);
                out.set_message("server stopping");
                st->done(std::move(out));
            }
            return;
        }
        const uint64_t mid = st->mail_ids[st->index];
        std::string key =
            st->key_prefix + ":" + std::to_string(st->player_id) + ":" + std::to_string(mid);

        GameDbMailClaimRequest db_req;
        db_req.player_id = st->player_id;
        db_req.mail_id = mid;
        db_req.idempotency_key = key;
        db_req.trace_id = st->trace_id;
        db_req.inventory_soft_cap = kInventorySoftCap;
        IGameLogic &game_logic_1 = GameLogic::Instance();
        game_logic_1.CopyInventory(st->player_id, &db_req.bag_snapshot);

        repo->ClaimMailAttachmentsAsync(
            std::move(db_req), [st, start_next, mid](GameDbMailClaimResult db_rsp) {
                if (!PlayerSerialQueue::Instance().CompleteAsyncInFlight(
                        st->player_id, [st, start_next, mid, db_rsp = std::move(db_rsp)]() mutable {
                            const bool mem_ok =
                                MailService::Instance().ApplyClaimMemory(st->player_id, db_rsp);
                            game::MailClaimResult r;
                            r.set_mail_id(mid);
                            if (db_rsp.ok && !mem_ok) {
                                r.set_ok(false);
                                r.set_error_code(mail::err::kStateSyncRequired);
                                r.set_message("asset memory sync required");
                            } else {
                                r.set_ok(db_rsp.ok);
                                r.set_error_code(db_rsp.error_code);
                                r.set_message(db_rsp.message);
                            }
                            r.set_attachment_state(db_rsp.attachment_state);
                            FillClaimReceipt(db_rsp, &r);
                            st->results.push_back(std::move(r));
                            ++st->index;
                            // Complete 已清 inflight；下一封 RPC 前重新标记
                            PlayerSerialQueue::Instance().MarkAsyncInFlight(st->player_id);
                            (*start_next)();
                        })) {
                    game::GameResponse out;
                    auto *b = out.mutable_mail_batch_claim();
                    using namespace std::chrono;
                    b->set_server_time_utc(
                        duration_cast<seconds>(system_clock::now().time_since_epoch()).count());
                    b->set_ok(false);
                    b->set_error_code(mail::err::kServerStopping);
                    b->set_message("server stopping");
                    out.set_ok(false);
                    out.set_message("server stopping");
                    st->done(std::move(out));
                }
            });
    };

    (*start_next)();
    return true;
}

bool MailService::HandleMailClaim(const game::MailClaimReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_mail_claim();
    body->set_server_time_utc(NowUtc());
    if (!ready_ && !Init()) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInternal);
        body->set_message("mail not ready");
        rsp->set_message(body->message());
        return false;
    }
    game::MailClaimResult result;
    const bool ok =
        ClaimOne(req.player_id(), req.mail_id(), req.idempotency_key(), req.trace_id(), &result);
    *body->mutable_result() = result;
    body->set_ok(ok);
    body->set_error_code(result.error_code());
    body->set_message(result.message());
    body->set_mailbox_version(MailboxVersion(req.player_id()));
    rsp->set_ok(ok);
    rsp->set_message(result.message());
    return ok;
}

bool MailService::HandleMailBatchClaim(const game::MailBatchClaimReq &req,
                                       game::GameResponse *rsp) {
    auto *body = rsp->mutable_mail_batch_claim();
    body->set_server_time_utc(NowUtc());
    const auto &cfg = MailConfig::Instance().Values();
    if (req.mail_ids_size() == 0 || req.mail_ids_size() > cfg.batch_op_max) {
        rsp->set_ok(false);
        body->set_ok(false);
        body->set_error_code(mail::err::kInvalidArgument);
        body->set_message("mail_ids size invalid");
        rsp->set_message(body->message());
        return false;
    }
    // 按过期时间升序
    std::vector<std::pair<int64_t, uint64_t>> order;
    for (int i = 0; i < req.mail_ids_size(); ++i) {
        mail::MailInstanceRow row;
        IMailStore &mail_store_2 = MailStore::Instance();
        const MailLookup loaded = mail_store_2.LookupMail(req.mail_ids(i), &row);
        if (loaded != MailLookup::kHit || row.receiver_id != req.player_id()) {
            game::MailClaimResult denied;
            denied.set_mail_id(req.mail_ids(i));
            denied.set_ok(false);
            if (loaded == MailLookup::kError) {
                denied.set_error_code(mail::err::kInternal);
                denied.set_message("mail lookup failed");
            } else if (loaded == MailLookup::kMiss) {
                denied.set_error_code(mail::err::kMailNotFound);
                denied.set_message("not found");
            } else {
                denied.set_error_code(mail::err::kPermissionDenied);
                denied.set_message("permission denied");
            }
            *body->add_results() = denied;
            continue;
        }
        std::vector<mail::MailAttachmentRow> atts;
        IMailStore &mail_store_1 = MailStore::Instance();
        if (!mail_store_1.LoadAttachments(row.mail_id, &atts)) {
            game::MailClaimResult denied;
            denied.set_mail_id(row.mail_id);
            denied.set_ok(false);
            denied.set_error_code(mail::err::kInternal);
            denied.set_message("attachment lookup failed");
            *body->add_results() = denied;
            continue;
        }
        if (PayloadNeedsManualClaim(atts)) {
            game::MailClaimResult skipped;
            FillManualClaimSkip(row.mail_id, &skipped);
            *body->add_results() = skipped;
            continue;
        }
        order.push_back({row.expire_at, row.mail_id});
    }
    std::sort(order.begin(), order.end());

    int ok_n = 0;
    for (size_t i = 0; i < order.size(); ++i) {
        const uint64_t mid = order[i].second;
        std::string key = req.idempotency_key_prefix();
        if (key.empty())
            key = "batch_claim";
        key += ":" + std::to_string(req.player_id()) + ":" + std::to_string(mid);
        game::MailClaimResult r;
        if (ClaimOne(req.player_id(), mid, key, req.trace_id(), &r))
            ++ok_n;
        *body->add_results() = r;
    }
    body->set_ok(ok_n > 0);
    body->set_error_code(mail::err::kOk);
    body->set_message("batch done");
    body->set_mailbox_version(MailboxVersion(req.player_id()));
    rsp->set_ok(true);
    rsp->set_message("batch done");
    return true;
}
