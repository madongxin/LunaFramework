/**
 * @brief 背包加载、资产版本同步、奖励应用与运行时状态导入导出。
 */

#include "GameLogic.h"

#include "BrpcGameDbRepository.h"
#include "FormalMode.h"
#include "GameDbAssetStore.h"
#include "Logging.h"
#include "PlayerItemPersistQueue.h"
#include "PlayerItemStore.h"

#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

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
