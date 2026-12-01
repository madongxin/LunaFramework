/**
 * @file GameLogicAuth.cpp
 * @brief 登录、重连、登出、注册、会话校验与已认证绑定。
 * 从 GameLogic.cpp 原样搬迁，不改函数体。
 */
/**
 * @file GameLogic.cpp
 * @brief 玩法业务分发与内存态实现（Handle/Bind/AOI/资产同步）
 */

#include "GameLogic.h"

#include "AoiEvidence.h"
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

namespace {

struct TokenCacheEntry {
    std::string token;
    std::chrono::steady_clock::time_point expire{};
};

std::mutex g_token_cache_mu;
std::unordered_map<uint64_t, TokenCacheEntry> g_token_cache;
/** 移动很密，60 秒把每个玩家的 Redis 校验压到大约每分钟一次。顶号和解绑会立刻删条目，不靠 TTL 挡旧 token。 */
constexpr int kTokenCacheTtlSec = 60;
constexpr size_t kTokenCacheCap = 8192;

bool LookupTokenCache(uint64_t player_id, const std::string &token) {
    if (player_id == 0 || token.empty())
        return false;
    std::lock_guard<std::mutex> lk(g_token_cache_mu);
    const auto it = g_token_cache.find(player_id);
    if (it == g_token_cache.end())
        return false;
    if (it->second.token != token || std::chrono::steady_clock::now() >= it->second.expire)
        return false;
    return true;
}

void RememberTokenCache(uint64_t player_id, const std::string &token) {
    if (player_id == 0 || token.empty())
        return;
    std::lock_guard<std::mutex> lk(g_token_cache_mu);
    if (g_token_cache.size() >= kTokenCacheCap && g_token_cache.count(player_id) == 0)
        g_token_cache.erase(g_token_cache.begin());
    TokenCacheEntry e;
    e.token = token;
    e.expire = std::chrono::steady_clock::now() + std::chrono::seconds(kTokenCacheTtlSec);
    g_token_cache[player_id] = std::move(e);
}

}  // namespace

namespace gamelogic_internal {
uint64_t SessionTokenPlayerId(const game::GameRequest &req) {
    switch (req.body_case()) {
    case game::GameRequest::kConsumeItem:
        return req.consume_item().player_id();
    case game::GameRequest::kReleaseSkill:
        return req.release_skill().player_id();
    case game::GameRequest::kGrantItem:
        return req.grant_item().player_id();
    case game::GameRequest::kEnterMap:
        return req.enter_map().player_id();
    case game::GameRequest::kLeaveMap:
        return req.leave_map().player_id();
    case game::GameRequest::kMapPing:
        return req.map_ping().player_id();
    case game::GameRequest::kInteractPortal:
        return req.interact_portal().player_id();
    case game::GameRequest::kChatSend:
        return req.chat_send().player_id();
    case game::GameRequest::kFriendList:
        return req.friend_list().player_id();
    case game::GameRequest::kFriendSearch:
        return req.friend_search().player_id();
    case game::GameRequest::kFriendApply:
        return req.friend_apply().player_id();
    case game::GameRequest::kFriendAccept:
        return req.friend_accept().player_id();
    case game::GameRequest::kFriendReject:
        return req.friend_reject().player_id();
    case game::GameRequest::kFriendDelete:
        return req.friend_delete().player_id();
    case game::GameRequest::kFriendRequestList:
        return req.friend_request_list().player_id();
    case game::GameRequest::kFriendBlock:
        return req.friend_block().player_id();
    case game::GameRequest::kFriendUnblock:
        return req.friend_unblock().player_id();
    case game::GameRequest::kFriendBlockList:
        return req.friend_block_list().player_id();
    case game::GameRequest::kGetPlayerBrief:
        return req.get_player_brief().player_id();
    case game::GameRequest::kQueryOnlineState:
        return req.query_online_state().player_id();
    case game::GameRequest::kGetSelfProfile:
        return req.get_self_profile().player_id();
    case game::GameRequest::kMove:
        return req.move().player_id();
    case game::GameRequest::kWorldSnapshot:
        return req.world_snapshot().player_id();
    case game::GameRequest::kRespawn:
        return req.respawn().player_id();
    case game::GameRequest::kMailboxSummary:
        return req.mailbox_summary().player_id();
    case game::GameRequest::kMailList:
        return req.mail_list().player_id();
    case game::GameRequest::kMailGet:
        return req.mail_get().player_id();
    case game::GameRequest::kMailRead:
        return req.mail_read().player_id();
    case game::GameRequest::kMailClaim:
        return req.mail_claim().player_id();
    case game::GameRequest::kMailBatchClaim:
        return req.mail_batch_claim().player_id();
    case game::GameRequest::kMailFavorite:
        return req.mail_favorite().player_id();
    case game::GameRequest::kMailBatchRead:
        return req.mail_batch_read().player_id();
    case game::GameRequest::kMailBatchDelete:
        return req.mail_batch_delete().player_id();
    case game::GameRequest::kPlayerMailSend:
        return req.player_mail_send().sender_player_id();
    default:
        return 0;
    }
}

bool CommandNeedsSessionToken(game::GameRequest::BodyCase body) {
    const gameproto::CommandSpec *s = gameproto::FindCommandSpec(body);
    return s && s->needs_session_token;
}

}  // namespace gamelogic_internal

void GameLogic::InvalidateSessionTokenCache(uint64_t player_id) {
    if (player_id == 0)
        return;
    std::lock_guard<std::mutex> lk(g_token_cache_mu);
    g_token_cache.erase(player_id);
}

bool GameLogic::RequireSessionToken(const game::GameRequest &req, uint64_t player_id,
                                    game::GameResponse *rsp) {
    if (LookupTokenCache(player_id, req.session_token()))
        return true;
    std::string err;
    if (SessionRpcClient::Instance().ready()) {
        if (!SessionRpcClient::Instance().ValidateToken(player_id, req.session_token(), &err)) {
            const std::string why = err.empty() ? "session invalid" : err;
            rsp->set_ok(false);
            rsp->set_message(why);
            if (why.find("ONLINE") != std::string::npos ||
                why.find("disconnected") != std::string::npos ||
                why.find("session invalid") != std::string::npos ||
                why.find("invalid session token") != std::string::npos)
                rsp->set_error_code(gameproto::kErrFenceStale);
            else if (why.find("expired") != std::string::npos ||
                     why.find("not logged") != std::string::npos ||
                     why.find("not found") != std::string::npos)
                rsp->set_error_code(gameproto::kErrSessionExpired);
            LOG_WARN << "session token rejected player_id=" << player_id << " msg=" << why;
            InvalidateSessionTokenCache(player_id);
            return false;
        }
        RememberTokenCache(player_id, req.session_token());
        return true;
    }
    ISessionStore &sessions_6 = SessionStore::Instance();
    if (!sessions_6.Available())
        return true;
    ISessionStore &sessions_5 = SessionStore::Instance();
    if (!sessions_5.ValidateToken(player_id, req.session_token(), &err)) {
        const std::string why = err.empty() ? "session invalid" : err;
        rsp->set_ok(false);
        rsp->set_message(why);
        if (why.find("ONLINE") != std::string::npos ||
            why.find("disconnected") != std::string::npos ||
            why.find("session invalid") != std::string::npos ||
            why.find("invalid session token") != std::string::npos)
            rsp->set_error_code(gameproto::kErrFenceStale);
        else if (why.find("expired") != std::string::npos ||
                 why.find("not logged") != std::string::npos ||
                 why.find("not found") != std::string::npos)
            rsp->set_error_code(gameproto::kErrSessionExpired);
        LOG_WARN << "session token rejected player_id=" << player_id << " msg=" << why;
        InvalidateSessionTokenCache(player_id);
        return false;
    }
    RememberTokenCache(player_id, req.session_token());
    RememberTokenCache(player_id, req.session_token());
    return true;
}

bool GameLogic::HandleLogin(const game::LoginReq &req, game::GameResponse *rsp) {
    (void)req;
    auto *body = rsp->mutable_login();
    body->set_ok(false);
    body->set_message(
        "login must be orchestrated by Gateway via Auth+Session; GameLogic rejects credentials");
    rsp->set_ok(false);
    rsp->set_message(body->message());
    LOG_WARN << "HandleLogin rejected: GameLogic no longer performs Auth/Session Login RPC";
    return false;
}

namespace {

void RowToAttributes(const PlayerProfileRow &row, game::PlayerAttributes *out) {
    if (!out)
        return;
    out->set_player_id(row.player_id);
    out->set_player_name(row.player_name);
    out->set_hp(row.hp);
    out->set_max_hp(row.max_hp);
    out->set_mp(row.mp);
    out->set_max_mp(row.max_mp);
    out->set_attack(row.attack);
    out->set_spell_power(row.spell_power);
    out->set_defense(row.defense);
    out->set_magic_resistance(row.magic_resistance);
    out->set_crit_chance(row.crit_chance);
    out->set_crit_damage(row.crit_damage);
    out->set_move_speed(row.move_speed);
    out->set_attack_speed(row.attack_speed);
    out->set_stats_version(row.stats_version);
}

void FillCompiledDefaultProfile(uint64_t player_id, game::PlayerAttributes *out) {
    if (!out)
        return;
    out->Clear();
    out->set_player_id(player_id);
    out->set_player_name("player");
    out->set_hp(100);
    out->set_max_hp(100);
    out->set_mp(100);
    out->set_max_mp(100);
    out->set_attack(10);
    out->set_spell_power(10);
    out->set_defense(5);
    out->set_magic_resistance(5);
    out->set_crit_chance(0.05f);
    out->set_crit_damage(1.5f);
    out->set_move_speed(10.0f);
    out->set_attack_speed(1.0f);
    out->set_stats_version(1);
}

}  // namespace

bool GameLogic::LoadProfileUnlocked(uint64_t player_id, game::PlayerAttributes *out,
                                    std::string *err) {
    if (!out) {
        if (err)
            *err = "bad arg";
        return false;
    }
    if (FormalModeEnabled() && BrpcGameDbRepository::Instance().started()) {
        if (!BrpcGameDbRepository::Instance().LoadPlayerProfile(player_id, true, out, err)) {
            if (err && err->empty())
                *err = "ERR_PLAYER_LOAD_FAILED";
            return false;
        }
        return true;
    }
    if (PlayerProfileStore::Instance().Available() ||
        PlayerProfileStore::Instance().EnsureTable()) {
        PlayerProfileRow row;
        std::string load_err;
        if (!PlayerProfileStore::Instance().Load(player_id, &row, &load_err)) {
            if (err)
                *err = load_err.empty() ? "profile load failed" : load_err;
            return false;
        }
        if (!row.exists) {
            AccountAuthRow acc;
            std::string name = "player";
            if (PlayerAccountStore::Instance().LoadAuth(player_id, &acc) && acc.exists &&
                !acc.display_name.empty())
                name = acc.display_name;
            if (!PlayerProfileStore::Instance().EnsureDefault(player_id, name, &load_err) ||
                !PlayerProfileStore::Instance().Load(player_id, &row, &load_err) || !row.exists) {
                if (err)
                    *err = load_err.empty() ? "ERR_PROFILE_NOT_FOUND" : load_err;
                return false;
            }
        }
        RowToAttributes(row, out);
        return true;
    }
    if (FormalModeEnabled()) {
        if (err)
            *err = "ERR_PLAYER_LOAD_FAILED";
        return false;
    }
    FillCompiledDefaultProfile(player_id, out);
    return true;
}

bool GameLogic::GetPlayerAttributes(uint64_t player_id, game::PlayerAttributes *out) {
    if (!out || player_id == 0)
        return false;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = profiles_.find(player_id);
    if (it == profiles_.end())
        return false;
    *out = it->second;
    return true;
}

/** 已认证加载：画像+背包；失败 fail-closed。不接收凭证。 */
bool GameLogic::BindAuthenticatedPlayer(uint64_t player_id, std::string *err,
                                        game::PlayerAttributes *profile_out) {
    InvalidateSessionTokenCache(player_id);
    {
        std::lock_guard<std::mutex> lk(mu_);
        player_load_ok_.erase(player_id);
    }
    if (!EnsurePlayerLoaded(player_id, err))
        return false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = profiles_.find(player_id);
        if (it != profiles_.end()) {
            if (profile_out)
                *profile_out = it->second;
            if (!FormalModeEnabled())
                PlayerItemPersistQueue::Instance().MarkOnline(player_id);
            return true;
        }
    }
    game::PlayerAttributes prof;
    if (!LoadProfileUnlocked(player_id, &prof, err)) {
        std::lock_guard<std::mutex> lk(mu_);
        player_load_ok_[player_id] = false;
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        profiles_[player_id] = prof;
        if (!FormalModeEnabled())
            PlayerItemPersistQueue::Instance().MarkOnline(player_id);
    }
    if (profile_out)
        *profile_out = prof;
    if (BrpcGameDbRepository::Instance().started()) {
        BrpcGameDbRepository::LastSafePos pos;
        std::string lerr;
        if (BrpcGameDbRepository::Instance().LoadLastSafePosition(player_id, &pos, &lerr) &&
            pos.exists) {
            std::lock_guard<std::mutex> lk(mu_);
            auto &slot = last_safe_[player_id];
            slot.realm_id = pos.realm_id != 0 ? pos.realm_id : 1;
            slot.map_template_id = pos.map_template_id;
            slot.x = pos.x;
            slot.y = pos.y;
            slot.z = pos.z;
            slot.yaw = pos.yaw;
            slot.position_version = pos.position_version;
            slot.dirty = false;
        }
    }
    return true;
}

bool GameLogic::HandleReconnect(const game::ReconnectReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_reconnect();
    if (SessionRpcClient::Instance().ready()) {
        if (!SessionRpcClient::Instance().Reconnect(req, body)) {
            body->set_ok(false);
            body->set_message("session rpc failed");
        }
    } else {
        ISessionStore &sessions_4 = SessionStore::Instance();
        sessions_4.Reconnect(req, body);
    }
    rsp->set_ok(body->ok());
    rsp->set_message(body->message());
    if (body->ok()) {
        PlayerItemPersistQueue::Instance().MarkOnline(req.player_id());
    }
    return body->ok();
}

bool GameLogic::HandleValidateSession(const game::ValidateSessionReq &req,
                                      game::GameResponse *rsp) {
    auto *body = rsp->mutable_validate_session();
    ISessionStore &sessions_3 = SessionStore::Instance();
    sessions_3.Validate(req, body);
    rsp->set_ok(body->ok());
    rsp->set_message(body->message());
    return body->ok();
}

bool GameLogic::HandleCheckOnline(const game::CheckOnlineReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_check_online();
    ISessionStore &sessions_2 = SessionStore::Instance();
    sessions_2.CheckOnline(req, body);
    rsp->set_ok(body->ok());
    rsp->set_message(body->message());
    return body->ok();
}

bool GameLogic::HandleLogout(const game::LogoutReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_logout();
    if (SessionRpcClient::Instance().ready()) {
        if (!SessionRpcClient::Instance().Logout(req, body)) {
            body->set_ok(false);
            body->set_message("session rpc failed");
        }
    } else {
        ISessionStore &sessions_1 = SessionStore::Instance();
        sessions_1.Logout(req, body);
    }
    rsp->set_ok(body->ok());
    rsp->set_message(body->message());
    if (body->ok()) {
        InvalidateSessionTokenCache(req.player_id());
        PlayerItemPersistQueue::Instance().MarkOffline(req.player_id());
        AoiPushBatch pushes;
        IMapRuntime &map_runtime_1 = MapRuntime::Instance();
        map_runtime_1.LeaveAll(req.player_id(), &pushes);
        MapInstanceRegistry::Instance().RemovePlayerFromAll(req.player_id());
        IPlacementStore &placement_1 = PlacementStore::Instance();
        placement_1.ReleaseByPlayer(req.player_id());
        EmitAoi(pushes);
        FlushLastSafe(req.player_id(), "logout");
        std::lock_guard<std::mutex> lk(mu_);
        inventory_.erase(req.player_id());
        skill_cd_until_ms_.erase(req.player_id());
        profiles_.erase(req.player_id());
    }
    return body->ok();
}

bool GameLogic::HandleRegister(const game::RegisterReq &req, game::GameResponse *rsp) {
    (void)req;
    auto *body = rsp->mutable_register_();
    body->set_ok(false);
    body->set_message(
        "register must be orchestrated by Gateway via Auth→GameDB; GameLogic rejects");
    rsp->set_ok(false);
    rsp->set_message(body->message());
    LOG_WARN << "HandleRegister rejected: use Gateway→Auth→GameDB";
    return false;
}

bool GameLogic::HandleGetSelfProfile(const game::GetSelfProfileReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_get_self_profile();
    game::PlayerAttributes attrs;
    if (!GetPlayerAttributes(req.player_id(), &attrs)) {
        std::string err;
        if (!LoadProfileUnlocked(req.player_id(), &attrs, &err)) {
            body->set_ok(false);
            body->set_error_code("ERR_PROFILE_NOT_FOUND");
            body->set_message(err.empty() ? "profile not loaded" : err);
            rsp->set_ok(false);
            rsp->set_message(body->message());
            return false;
        }
        std::lock_guard<std::mutex> lk(mu_);
        profiles_[req.player_id()] = attrs;
    }
    body->set_ok(true);
    body->set_error_code("OK");
    body->set_message("ok");
    *body->mutable_profile() = attrs;
    rsp->set_ok(true);
    rsp->set_message("ok");
    return true;
}
