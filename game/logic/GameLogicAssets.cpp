/**
 * @file GameLogicAssets.cpp
 * @brief 背包、资产同步、Grant/Consume/FlushBag。
 * 从 GameLogic.cpp 原样搬迁，不改函数体。
 */
/**
 * @file GameLogic.cpp
 * @brief 玩法业务分发与内存态实现（Handle/Bind/AOI/资产同步）
 */

#include "GameLogic.h"

#include "AoiEvidence.h"
#include "ConfigTableCenter.h"
#include "AoiHoldGate.h"
#include "AoiPublishQueue.h"
#include "CommandSpec.h"
#include "FormalMode.h"
#include "ForwardMetaContext.h"
#include "FriendService.h"
#include "LogicMetrics.h"
#include "PacketTiming.h"
#include "MapCatalog.h"
#include "MapInstanceRegistry.h"
#include "MapPlacement.h"
#include "MapRuntime.h"
#include "MoveSendConfig.h"
#include "PublicError.h"
#include "SceneKind.h"

#include "MapLineView.h"
#include "PlacementAuthority.h"
#include "PlacementStore.h"
#include "PushReplayStore.h"
#include "SessionStore.h"
#include "AoiRecipientGate.h"
#include "BrpcGameDbRepository.h"
#include "GameLogicPush.h"
#include "GameLogicServiceImpl.h"
#include "GatewayPushClient.h"
#include "OpsMetrics.h"
#include "RpcOffloadPool.h"
#include "SessionRpcClient.h"
#include "session.pb.h"
#include "ConnectionPool.h"
#include "GameDbAssetStore.h"
#include "MailService.h"
#include "PlayerAccountStore.h"
#include "PlayerItemPersistQueue.h"
#include "PlayerItemStore.h"
#include "PlayerProfileStore.h"

#include "Logging.h"
#include "SocialText.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <memory>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <unordered_set>
#include <utility>
#include <vector>
#include "GameLogicEnvConfig.h"
#include "SessionTimingConfig.h"

#include "GameLogicInternal.h"

bool GameLogic::EnsurePlayerLoaded(uint64_t player_id, std::string *err) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (inventory_.count(player_id) != 0) {
            player_load_ok_[player_id] = true;
            if (skill_cd_until_ms_.count(player_id) == 0)
                skill_cd_until_ms_[player_id] = {};
            return true;
        }
        if (player_load_ok_.count(player_id) && !player_load_ok_[player_id]) {
            if (err)
                *err = "player load previously failed";
            return false;
        }
    }

    std::map<uint32_t, uint32_t> loaded;
    uint64_t ver = 1;
    bool failed = false;
    std::string load_err;
    bool from_mysql = false;
    if (FormalModeEnabled()) {
        if (!BrpcGameDbRepository::Instance().started()) {
            failed = true;
            load_err = "gamedb unavailable";
        } else if (!BrpcGameDbRepository::Instance().LoadInventory(player_id, &loaded, &ver,
                                                                   &load_err)) {
            failed = true;
            if (load_err.empty())
                load_err = "gamedb load failed";
        }
    }
    if (!failed && !FormalModeEnabled()) {
        from_mysql = true;
        if (!PlayerItemStore::Instance().LoadInventoryAggregate(player_id, &loaded))
            loaded.clear();
    }

    std::lock_guard<std::mutex> lk(mu_);
    if (inventory_.count(player_id) != 0) {
        player_load_ok_[player_id] = true;
        return true;
    }
    if (failed) {
        player_load_ok_[player_id] = false;
        if (err)
            *err = load_err;
        LOG_WARN << "EnsurePlayerLoaded fail player_id=" << player_id << " err=" << load_err;
        return false;
    }
    inventory_[player_id] = std::move(loaded);
    if (asset_version_.count(player_id) == 0)
        asset_version_[player_id] = ver == 0 ? 1 : ver;
    if (skill_cd_until_ms_.count(player_id) == 0)
        skill_cd_until_ms_[player_id] = {};
    player_load_ok_[player_id] = true;
    if (FormalModeEnabled()) {
        LOG_INFO << "EnsurePlayerLoaded from GameDB player_id=" << player_id
                 << " kinds=" << inventory_[player_id].size()
                 << " ver=" << asset_version_[player_id];
    } else if (from_mysql && !inventory_[player_id].empty()) {
        LOG_INFO << "EnsurePlayer loaded bag from DB player_id=" << player_id
                 << " kinds=" << inventory_[player_id].size();
    }
    return true;
}

void GameLogic::EnsurePlayer(uint64_t player_id) {
    // 非 Formal 兼容：保证 key 存在，避免调用方 operator[] 歧义。此处禁止远程 IO。
    if (inventory_.count(player_id) == 0 && !FormalModeEnabled()) {
        inventory_[player_id] = {};
        skill_cd_until_ms_[player_id] = {};
        asset_version_[player_id] = 1;
        player_load_ok_[player_id] = true;
    }
}

uint32_t GameLogic::GetItemCount(uint64_t player_id, uint32_t item_id) {
    std::string err;
    (void)EnsurePlayerLoaded(player_id, &err);
    std::lock_guard<std::mutex> lk(mu_);
    EnsurePlayer(player_id);
    return inventory_[player_id][item_id];
}

void GameLogic::CopyInventory(uint64_t player_id, std::unordered_map<uint32_t, uint32_t> *out) {
    if (!out)
        return;
    out->clear();
    std::string err;
    (void)EnsurePlayerLoaded(player_id, &err);
    std::lock_guard<std::mutex> lk(mu_);
    EnsurePlayer(player_id);
    for (const auto &kv : inventory_[player_id])
        (*out)[kv.first] = kv.second;
}

bool GameLogic::ApplyItemReward(uint64_t player_id, uint32_t item_id, uint32_t count) {
    if (count == 0)
        return false;
    std::string err;
    (void)EnsurePlayerLoaded(player_id, &err);
    std::lock_guard<std::mutex> lk(mu_);
    EnsurePlayer(player_id);
    inventory_[player_id][item_id] += count;
    return true;
}

bool GameLogic::LoadAssetsFromGameDbUnlocked(uint64_t player_id, std::map<uint32_t, uint32_t> *bag,
                                             uint64_t *ver) {
    if (!bag || !ver)
        return false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (reload_blocked_for_test_)
            return false;
        if (reload_override_for_test_) {
            *bag = reload_override_bag_;
            *ver = reload_override_ver_;
            return true;
        }
    }
    bag->clear();
    *ver = 0;
    if (FormalModeEnabled() && BrpcGameDbRepository::Instance().started()) {
        std::string load_err;
        if (!BrpcGameDbRepository::Instance().LoadInventory(player_id, bag, ver, &load_err)) {
            LOG_WARN << "LoadAssetsFromGameDb brpc fail player=" << player_id
                     << " err=" << load_err;
            return false;
        }
        if (*ver == 0)
            *ver = 1;
        return true;
    }
    if (GameDbAssetStore::Instance().Available() || GameDbAssetStore::Instance().EnsureTables()) {
        if (!GameDbAssetStore::Instance().LoadInventory(player_id, bag, ver)) {
            LOG_WARN << "LoadAssetsFromGameDb mysql fail player=" << player_id;
            return false;
        }
        if (*ver == 0)
            *ver = 1;
        return true;
    }
    (void)player_id;
    return false;
}

bool GameLogic::TryReloadAssets(uint64_t player_id) {
    std::map<uint32_t, uint32_t> bag;
    uint64_t ver = 0;
    if (!LoadAssetsFromGameDbUnlocked(player_id, &bag, &ver))
        return false;
    std::lock_guard<std::mutex> lk(mu_);
    inventory_[player_id] = std::move(bag);
    asset_version_[player_id] = ver;
    asset_dirty_.erase(player_id);
    player_load_ok_[player_id] = true;
    return true;
}

bool GameLogic::IsAssetDirty(uint64_t player_id) {
    std::lock_guard<std::mutex> lk(mu_);
    return asset_dirty_.count(player_id) != 0 && asset_dirty_[player_id];
}

bool GameLogic::EnsureAssetsSynced(uint64_t player_id) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        const auto it = asset_dirty_.find(player_id);
        if (it == asset_dirty_.end() || !it->second)
            return true;
    }
    if (TryReloadAssets(player_id))
        return true;
    LOG_WARN << "EnsureAssetsSynced failed player=" << player_id << " STATE_SYNC_REQUIRED";
    return false;
}

bool GameLogic::ReloadAuthoritativeAssets(uint64_t player_id) {
    if (TryReloadAssets(player_id))
        return true;
    std::lock_guard<std::mutex> lk(mu_);
    asset_dirty_[player_id] = true;
    return false;
}

void GameLogic::SetAssetReloadBlockedForTest(bool v) {
    std::lock_guard<std::mutex> lk(mu_);
    reload_blocked_for_test_ = v;
}

void GameLogic::SetAssetApplyBlockedForTest(bool v) {
    std::lock_guard<std::mutex> lk(mu_);
    apply_blocked_for_test_ = v;
}

void GameLogic::SetAssetReloadOverrideForTest(const std::map<uint32_t, uint32_t> &bag,
                                              uint64_t ver) {
    std::lock_guard<std::mutex> lk(mu_);
    reload_override_for_test_ = true;
    reload_override_bag_ = bag;
    reload_override_ver_ = ver;
}

void GameLogic::ClearAssetReloadOverrideForTest() {
    std::lock_guard<std::mutex> lk(mu_);
    reload_override_for_test_ = false;
    reload_override_bag_.clear();
    reload_override_ver_ = 0;
}

bool GameLogic::ApplyItemRewardsWithVersion(uint64_t player_id,
                                            const std::vector<GameDbGrantedItem> &grants,
                                            uint64_t committed_asset_version) {
    if (player_id == 0 || committed_asset_version == 0)
        return false;
    std::string load_err;
    (void)EnsurePlayerLoaded(player_id, &load_err);
    bool need_reload = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        EnsurePlayer(player_id);
        const uint64_t cur = asset_version_[player_id];
        const bool dirty = asset_dirty_.count(player_id) != 0 && asset_dirty_[player_id];
        if (dirty) {
            need_reload = true;
        } else if (cur == committed_asset_version) {
            return true;
        } else if (cur > committed_asset_version) {
            return true;
        } else if (!apply_blocked_for_test_ && committed_asset_version == cur + 1 &&
                   !grants.empty()) {
            std::map<uint32_t, uint32_t> next = inventory_[player_id];
            bool overflow = false;
            for (const auto &g : grants) {
                if (g.count == 0)
                    continue;
                if (g.asset_id > 0xFFFFFFFFu) {
                    overflow = true;
                    break;
                }
                const uint32_t item_id = static_cast<uint32_t>(g.asset_id);
                const uint64_t sum = static_cast<uint64_t>(next[item_id]) + g.count;
                if (sum > 0xFFFFFFFFu) {
                    overflow = true;
                    break;
                }
                next[item_id] = static_cast<uint32_t>(sum);
            }
            if (!overflow) {
                inventory_[player_id] = std::move(next);
                asset_version_[player_id] = committed_asset_version;
                asset_dirty_.erase(player_id);
                return true;
            }
            need_reload = true;
            LOG_WARN << "ApplyItemRewardsWithVersion overflow player=" << player_id << " -> reload";
        } else {
            need_reload = true;
            LOG_WARN << "ApplyItemRewardsWithVersion stale/gap player=" << player_id
                     << " mem=" << cur << " committed=" << committed_asset_version
                     << " apply_blocked=" << (apply_blocked_for_test_ ? 1 : 0) << " -> reload";
        }
    }
    (void)need_reload;
    if (!TryReloadAssets(player_id)) {
        std::lock_guard<std::mutex> lk(mu_);
        asset_dirty_[player_id] = true;
        return false;
    }
    std::lock_guard<std::mutex> lk(mu_);
    if (asset_version_[player_id] >= committed_asset_version) {
        asset_dirty_.erase(player_id);
        return true;
    }
    asset_dirty_[player_id] = true;
    return false;
}

uint64_t GameLogic::GetAssetVersion(uint64_t player_id) {
    std::string err;
    (void)EnsurePlayerLoaded(player_id, &err);
    std::lock_guard<std::mutex> lk(mu_);
    EnsurePlayer(player_id);
    return asset_version_[player_id];
}

bool GameLogic::RollbackItemReward(uint64_t player_id, uint32_t item_id, uint32_t count) {
    std::string err;
    (void)EnsurePlayerLoaded(player_id, &err);
    std::lock_guard<std::mutex> lk(mu_);
    EnsurePlayer(player_id);
    auto &n = inventory_[player_id][item_id];
    if (n < count)
        n = 0;
    else
        n -= count;
    ++asset_version_[player_id];
    return true;
}

bool GameLogic::ExportRuntimeState(uint64_t player_id, std::map<uint32_t, uint32_t> *bag,
                                   std::map<uint32_t, int64_t> *skill_cds,
                                   uint64_t *asset_version) {
    if (!bag || !skill_cds)
        return false;
    std::string err;
    (void)EnsurePlayerLoaded(player_id, &err);
    std::lock_guard<std::mutex> lk(mu_);
    EnsurePlayer(player_id);
    *bag = inventory_[player_id];
    *skill_cds = skill_cd_until_ms_[player_id];
    if (asset_version)
        *asset_version = asset_version_[player_id];
    return true;
}

bool GameLogic::ImportRuntimeState(uint64_t player_id, const std::map<uint32_t, uint32_t> &bag,
                                   const std::map<uint32_t, int64_t> &skill_cds,
                                   uint64_t asset_version) {
    if (player_id == 0)
        return false;
    std::lock_guard<std::mutex> lk(mu_);
    inventory_[player_id] = bag;
    skill_cd_until_ms_[player_id] = skill_cds;
    asset_version_[player_id] = asset_version == 0 ? 1 : asset_version;
    player_load_ok_[player_id] = true;
    asset_dirty_.erase(player_id);
    return true;
}

namespace {

std::mutex g_item_idem_mu;
std::unordered_map<std::string, uint32_t> g_item_idem_remain;

std::string ItemIdemKey(const char *op, uint64_t player_id, uint32_t item_id, uint32_t count) {
    const ForwardRouteMeta *m = ForwardMetaContext::Get();
    if (!m || m->client_seq == 0)
        return {};
    return m->session_id + ":" + std::to_string(m->client_seq) + ":" + op + ":" +
           std::to_string(player_id) + ":" + std::to_string(item_id) + ":" + std::to_string(count);
}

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
    if (FormalModeEnabled()) {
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
        std::string idem = "logic:consume:";
        if (const ForwardRouteMeta *m = ForwardMetaContext::Get()) {
            idem += m->session_id + ":" + std::to_string(m->client_seq) +
                    ":consume:" + std::to_string(req.player_id()) + ":" +
                    std::to_string(req.item_id()) + ":" + std::to_string(req.count());
        } else {
            idem += std::to_string(req.player_id()) + ":" + std::to_string(req.item_id()) + ":" +
                    std::to_string(req.count()) + ":v" + std::to_string(expect);
        }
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
        game::GameResponse notify;
        notify.set_ok(true);
        notify.set_message("item_changed");
        *notify.mutable_consume_item() = *body;
        std::string payload;
        if (notify.SerializeToString(&payload))
            GameLogicPush::PushToBoundGateway("", req.player_id(), "", "item_changed", payload,
                                              true, true, 0);
        return true;
    }
    const std::string consume_idem =
        ItemIdemKey("consume", req.player_id(), req.item_id(), req.count());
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
    game::GameResponse notify;
    notify.set_ok(true);
    notify.set_message("item_changed");
    *notify.mutable_consume_item() = *body;
    std::string payload;
    if (notify.SerializeToString(&payload))
        GameLogicPush::PushToBoundGateway("", req.player_id(), "", "item_changed", payload, true,
                                          true, 0);
    return true;
}

bool GameLogic::HandleReleaseSkill(const game::ReleaseSkillReq &req, game::GameResponse *rsp) {
    {
        std::string load_err;
        (void)EnsurePlayerLoaded(req.player_id(), &load_err);
    }
    LOG_INFO << "[release_skill] recv player_id=" << req.player_id()
             << " skill_id=" << req.skill_id() << " target=(" << req.target_x() << ","
             << req.target_y() << ")";
    std::lock_guard<std::mutex> lk(mu_);
    EnsurePlayer(req.player_id());
    const int64_t now = NowMs();
    auto &cds = skill_cd_until_ms_[req.player_id()];
    if (cds[req.skill_id()] > now) {
        const uint32_t left = static_cast<uint32_t>(cds[req.skill_id()] - now);
        rsp->set_ok(false);
        rsp->set_message("skill on cooldown");
        auto *body = rsp->mutable_release_skill();
        body->set_ok(false);
        body->set_message("cooldown");
        body->set_cooldown_ms(left);
        LOG_WARN << "[release_skill] cooldown player_id=" << req.player_id()
                 << " skill_id=" << req.skill_id() << " left_ms=" << left;
        return false;
    }
    int64_t cd = (req.skill_id() == 2001) ? 3000 : 1500;
    if (const auto cfg = ConfigTableCenter::Instance().Current()) {
        if (const SkillTableRow *sk = cfg->FindSkill(req.skill_id())) {
            cd = sk->cooldown_ms;
        }
    }
    cds[req.skill_id()] = now + cd;
    std::ostringstream os;
    os << "skill " << req.skill_id() << " cast at (" << req.target_x() << "," << req.target_y()
       << ")";
    rsp->set_ok(true);
    rsp->set_message(os.str());
    auto *body = rsp->mutable_release_skill();
    body->set_ok(true);
    body->set_message("cast ok");
    body->set_cooldown_ms(static_cast<uint32_t>(cd));
    LOG_INFO << "[release_skill] ok player_id=" << req.player_id() << " skill_id=" << req.skill_id()
             << " cooldown_ms=" << cd << " " << os.str();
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
    uint32_t bag_total = 0;
    const std::string grant_idem = ItemIdemKey("grant", req.player_id(), item_id, req.count());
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

    if (FormalModeEnabled()) {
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
        std::string idem = "logic:grant:";
        if (const ForwardRouteMeta *m = ForwardMetaContext::Get()) {
            idem += m->session_id + ":" + std::to_string(m->client_seq) +
                    ":grant:" + std::to_string(req.player_id()) + ":" + std::to_string(item_id) +
                    ":" + std::to_string(req.count());
        } else {
            idem += std::to_string(req.player_id()) + ":" + std::to_string(item_id) + ":" +
                    std::to_string(req.count()) + ":v" + std::to_string(expect);
        }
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
        game::GameResponse notify;
        notify.set_ok(true);
        notify.set_message("item_changed");
        *notify.mutable_grant_item() = *body;
        std::string payload;
        if (notify.SerializeToString(&payload))
            GameLogicPush::PushToBoundGateway("", req.player_id(), "", "item_changed", payload,
                                              true, true, 0);
        return true;
    }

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
    game::GameResponse notify;
    notify.set_ok(true);
    notify.set_message("item_changed");
    *notify.mutable_grant_item() = *body;
    std::string payload;
    if (notify.SerializeToString(&payload))
        GameLogicPush::PushToBoundGateway("", req.player_id(), "", "item_changed", payload, true,
                                          true, 0);
    return true;
}

bool GameLogic::FlushBag(uint64_t player_id, const std::string &reason) {
    game::FlushBagReq req;
    req.set_player_id(player_id);
    req.set_reason(reason);
    game::GameResponse rsp;
    return HandleFlushBag(req, &rsp);
}

bool GameLogic::HandleFlushBag(const game::FlushBagReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_flush_bag();
    PlayerItemPersistQueue::Instance().MarkOffline(req.player_id());
    body->set_ok(true);
    body->set_message(req.reason().empty() ? "flushed" : req.reason());
    rsp->set_ok(true);
    rsp->set_message(body->message());
    LOG_INFO << "FlushBag player_id=" << req.player_id() << " reason=" << req.reason();
    return true;
}
