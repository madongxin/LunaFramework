/**
 * @brief 道具消耗与发放。保留各自的校验、回放、落库与推送顺序。
 */

#include "GameLogic.h"

#include "BrpcGameDbRepository.h"
#include "ConnectionPool.h"
#include "FormalMode.h"
#include "ForwardMetaContext.h"
#include "GameLogicPush.h"
#include "ItemMutationKey.h"
#include "Logging.h"
#include "PlayerItemPersistQueue.h"
#include "PlayerItemStore.h"

#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>

namespace {

std::mutex g_item_idem_mu;
std::unordered_map<std::string, uint32_t> g_item_idem_remain;

bool RecallItemIdem(const std::string &key, uint32_t *remain) {
    if (key.empty() || !remain)
        return false;
    std::lock_guard<std::mutex> lk(g_item_idem_mu);
    const auto it = g_item_idem_remain.find(key);
    if (it == g_item_idem_remain.end())
        return false;
    *remain = it->second;
    return true;
}

void StoreItemIdem(const std::string &key, uint32_t remain) {
    if (key.empty())
        return;
    std::lock_guard<std::mutex> lk(g_item_idem_mu);
    if (g_item_idem_remain.size() > 10000)
        g_item_idem_remain.clear();
    g_item_idem_remain[key] = remain;
}


// 推送只复制本次道具结果，避免带上原响应中的其他字段。
void PushItemChange(uint64_t player_id, const game::GameResponse &rsp) {
    game::GameResponse notify;
    notify.set_ok(true);
    notify.set_message("item_changed");
    if (rsp.has_consume_item())
        *notify.mutable_consume_item() = rsp.consume_item();
    else
        *notify.mutable_grant_item() = rsp.grant_item();
    std::string payload;
    if (notify.SerializeToString(&payload))
        GameLogicPush::PushToBoundGateway("", player_id, "", "item_changed", payload, true,
                                          true, 0);
}

}  // namespace

bool GameLogic::HandleConsumeItem(const game::ConsumeItemReq &req, game::GameResponse *rsp) {
    LOG_INFO << "[consume_item] recv player_id=" << req.player_id() << " item_id=" << req.item_id()
             << " count=" << req.count();
    if (req.count() == 0) {
        rsp->set_ok(false);
        rsp->set_message("count must be > 0");
        return false;
    }
    {
        std::string load_err;
        (void)EnsurePlayerLoaded(req.player_id(), &load_err);
    }
    if (!EnsureAssetsSynced(req.player_id())) {
        rsp->set_ok(false);
        rsp->set_message("STATE_SYNC_REQUIRED");
        auto *body = rsp->mutable_consume_item();
        body->set_ok(false);
        body->set_message("STATE_SYNC_REQUIRED");
        return false;
    }
    if (FormalModeEnabled())
        return ConsumeItemViaGameDb(req, rsp);
    return ConsumeItemLocally(req, rsp);
}

bool GameLogic::ConsumeItemViaGameDb(const game::ConsumeItemReq &req, game::GameResponse *rsp) {
    if (!BrpcGameDbRepository::Instance().started()) {
        rsp->set_ok(false);
        rsp->set_message("gamedb unavailable");
        return false;
    }
    uint64_t expect = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        EnsurePlayer(req.player_id());
        expect = asset_version_[req.player_id()];
    }
    const std::string idem = item_mutation::GameDbKey(
        "consume", req.player_id(), req.item_id(), req.count(), expect, ForwardMetaContext::Get());
    BrpcGameDbRepository::AssetMutationResult mr;
    if (!BrpcGameDbRepository::Instance().ApplyAssetMutation(
            req.player_id(), idem, expect, "CONSUME", req.item_id(), req.count(), "", &mr)) {
        rsp->set_ok(false);
        rsp->set_message(mr.message.empty() ? mr.error_code : mr.message);
        auto *body = rsp->mutable_consume_item();
        body->set_ok(false);
        body->set_message(rsp->message());
        body->set_remain_count(mr.remain_count);
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        EnsurePlayer(req.player_id());
        inventory_[req.player_id()][req.item_id()] = mr.remain_count;
        asset_version_[req.player_id()] = mr.asset_version;
    }
    rsp->set_ok(true);
    rsp->set_message("item consumed");
    auto *body = rsp->mutable_consume_item();
    body->set_ok(true);
    body->set_message("ok");
    body->set_remain_count(mr.remain_count);
    PushItemChange(req.player_id(), *rsp);
    return true;
}

bool GameLogic::ConsumeItemLocally(const game::ConsumeItemReq &req, game::GameResponse *rsp) {
    const std::string consume_idem =
        item_mutation::LocalKey("consume", req.player_id(), req.item_id(), req.count(),
                                ForwardMetaContext::Get());
    uint32_t recalled = 0;
    if (RecallItemIdem(consume_idem, &recalled)) {
        rsp->set_ok(true);
        rsp->set_message("item consumed");
        auto *body = rsp->mutable_consume_item();
        body->set_ok(true);
        body->set_message("idempotent");
        body->set_remain_count(recalled);
        return true;
    }
    uint32_t remain = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        EnsurePlayer(req.player_id());
        auto &inv = inventory_[req.player_id()];
        if (inv[req.item_id()] < req.count()) {
            rsp->set_ok(false);
            std::ostringstream os;
            os << "not enough item " << req.item_id() << ", have " << inv[req.item_id()];
            rsp->set_message(os.str());
            auto *body = rsp->mutable_consume_item();
            body->set_ok(false);
            body->set_message(rsp->message());
            body->set_remain_count(inv[req.item_id()]);
            LOG_WARN << "[consume_item] fail player_id=" << req.player_id()
                     << " item_id=" << req.item_id() << " have=" << inv[req.item_id()]
                     << " need=" << req.count();
            return false;
        }
        inv[req.item_id()] -= req.count();
        ++asset_version_[req.player_id()];
        remain = inv[req.item_id()];
    }
    if (ConnectionPool::getconnectionPool()->isInitialized()) {
        if (!PlayerItemStore::Instance().SetCount(req.player_id(), req.item_id(), remain)) {
            std::lock_guard<std::mutex> lk(mu_);
            inventory_[req.player_id()][req.item_id()] += req.count();
            if (asset_version_[req.player_id()] > 0)
                --asset_version_[req.player_id()];
            rsp->set_ok(false);
            rsp->set_message("item persist failed");
            auto *fail = rsp->mutable_consume_item();
            fail->set_ok(false);
            fail->set_message(rsp->message());
            fail->set_remain_count(inventory_[req.player_id()][req.item_id()]);
            return false;
        }
        PendingPlayerItem snap;
        snap.player_id = req.player_id();
        snap.item_id = req.item_id();
        snap.count = remain;
        snap.snapshot = true;
        PlayerItemPersistQueue::Instance().Enqueue(snap);
    }
    StoreItemIdem(consume_idem, remain);
    rsp->set_ok(true);
    rsp->set_message("item consumed");
    auto *body = rsp->mutable_consume_item();
    body->set_ok(true);
    body->set_message("ok");
    body->set_remain_count(remain);
    LOG_INFO << "[consume_item] ok player_id=" << req.player_id() << " item_id=" << req.item_id()
             << " remain=" << remain;
    PushItemChange(req.player_id(), *rsp);
    return true;
}

// 道具发放业务：
//   1) 校验参数并更新内存 inventory_（与 consume_item 同一套聚合背包）
//   2) 构造 PendingPlayerItem 入队，由 PlayerItemPersistQueue 每 5 分钟或 logout 写入 player_item
//   3) 响应 instance_id=0 表示尚未落库；bag_total 为当前内存中该道具总数
bool GameLogic::HandleGrantItem(const game::GrantItemReq &req, game::GameResponse *rsp) {
    LOG_INFO << "[grant_item] recv player_id=" << req.player_id() << " item_id=" << req.item_id()
             << " count=" << req.count();
    auto *body = rsp->mutable_grant_item();
    // 公网命令面封闭：仅显式联调开关允许（Formal 恒拒绝）
    if (!AllowUnsafeDebugCommandsEnv()) {
        rsp->set_ok(false);
        rsp->set_message("ERR_COMMAND_FORBIDDEN");
        body->set_ok(false);
        body->set_message(rsp->message());
        return false;
    }
    {
        std::string load_err;
        (void)EnsurePlayerLoaded(req.player_id(), &load_err);
    }
    if (!EnsureAssetsSynced(req.player_id())) {
        rsp->set_ok(false);
        rsp->set_message("STATE_SYNC_REQUIRED");
        body->set_ok(false);
        body->set_message("STATE_SYNC_REQUIRED");
        return false;
    }
    if (req.player_id() == 0 || req.item_id() == 0 || req.count() == 0) {
        rsp->set_ok(false);
        rsp->set_message("invalid player_id, item_id or count");
        body->set_ok(false);
        body->set_message(rsp->message());
        return false;
    }
    if (req.item_id() > 0xFFFFFFFFu) {
        rsp->set_ok(false);
        rsp->set_message("item_id too large");
        body->set_ok(false);
        body->set_message(rsp->message());
        return false;
    }
    const uint32_t item_id = static_cast<uint32_t>(req.item_id());
    const std::string grant_idem =
        item_mutation::LocalKey("grant", req.player_id(), item_id, req.count(),
                                ForwardMetaContext::Get());
    uint32_t recalled_grant = 0;
    if (RecallItemIdem(grant_idem, &recalled_grant)) {
        rsp->set_ok(true);
        rsp->set_message("item granted");
        body->set_ok(true);
        body->set_message("idempotent");
        body->set_instance_id(0);
        body->set_bag_total(recalled_grant);
        return true;
    }

    if (FormalModeEnabled())
        return GrantItemViaGameDb(req, rsp, item_id, body);
    return GrantItemLocally(req, rsp, item_id, body, grant_idem);
}

bool GameLogic::GrantItemViaGameDb(const game::GrantItemReq &req, game::GameResponse *rsp,
                                   uint32_t item_id, game::GrantItemRsp *body) {
    uint32_t bag_total = 0;
    if (!BrpcGameDbRepository::Instance().started()) {
        rsp->set_ok(false);
        rsp->set_message("gamedb unavailable");
        body->set_ok(false);
        body->set_message(rsp->message());
        return false;
    }
    uint64_t expect = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        EnsurePlayer(req.player_id());
        expect = asset_version_[req.player_id()];
    }
    const std::string idem = item_mutation::GameDbKey(
        "grant", req.player_id(), item_id, req.count(), expect, ForwardMetaContext::Get());
    BrpcGameDbRepository::AssetMutationResult mr;
    if (!BrpcGameDbRepository::Instance().ApplyAssetMutation(
            req.player_id(), idem, expect, "GRANT", item_id, req.count(), "", &mr)) {
        rsp->set_ok(false);
        rsp->set_message(mr.message.empty() ? mr.error_code : mr.message);
        body->set_ok(false);
        body->set_message(rsp->message());
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        EnsurePlayer(req.player_id());
        inventory_[req.player_id()][item_id] = mr.remain_count;
        asset_version_[req.player_id()] = mr.asset_version;
        bag_total = mr.remain_count;
    }
    rsp->set_ok(true);
    rsp->set_message("item granted (gamedb)");
    body->set_ok(true);
    body->set_message(mr.idempotent_hit ? "idempotent" : "ok");
    body->set_instance_id(0);
    body->set_bag_total(bag_total);
    PushItemChange(req.player_id(), *rsp);
    return true;
}

bool GameLogic::GrantItemLocally(const game::GrantItemReq &req, game::GameResponse *rsp,
                                 uint32_t item_id, game::GrantItemRsp *body,
                                 const std::string &grant_idem) {
    uint32_t bag_total = 0;
    if (!ConnectionPool::getconnectionPool()->isInitialized()) {
        rsp->set_ok(false);
        rsp->set_message("mysql pool not initialized");
        body->set_ok(false);
        body->set_message(rsp->message());
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        EnsurePlayer(req.player_id());
        inventory_[req.player_id()][item_id] += req.count();
        ++asset_version_[req.player_id()];
        bag_total = inventory_[req.player_id()][item_id];
    }
    if (!PlayerItemStore::Instance().SetCount(req.player_id(), item_id, bag_total)) {
        std::lock_guard<std::mutex> lk(mu_);
        auto &slot = inventory_[req.player_id()][item_id];
        if (slot >= req.count())
            slot -= req.count();
        else
            slot = 0;
        if (asset_version_[req.player_id()] > 0)
            --asset_version_[req.player_id()];
        rsp->set_ok(false);
        rsp->set_message("item persist failed");
        body->set_ok(false);
        body->set_message(rsp->message());
        return false;
    }
    PendingPlayerItem pending;
    pending.player_id = req.player_id();
    pending.item_id = req.item_id();
    pending.count = bag_total;
    pending.expire_time_sec = req.expire_time_sec();
    pending.extra_data = req.extra_data();
    pending.snapshot = true;
    PlayerItemPersistQueue::Instance().Enqueue(pending);
    StoreItemIdem(grant_idem, bag_total);
    PlayerItemPersistQueue::Instance().MarkOnline(req.player_id());

    rsp->set_ok(true);
    rsp->set_message("item granted (queued, persist every 5min)");
    body->set_ok(true);
    body->set_message("queued");
    body->set_instance_id(0);
    body->set_bag_total(bag_total);
    LOG_INFO << "[grant_item] ok player_id=" << req.player_id() << " item_id=" << item_id
             << " bag_total=" << bag_total << " (db queued)";
    PushItemChange(req.player_id(), *rsp);
    return true;
}
