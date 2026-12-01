/**
 * @file SessionStoreSocial.cpp
 * 配额、好友缓存和在线推送。
 * 从 SessionStore.cpp 原样搬迁，不改函数体。
 */

#include "SessionStore.h"
#include "SessionStoreLua.h"
#include "game.pb.h"

#include "FriendEnvConfig.h"
#include "Logging.h"
#include "RedisClient.h"
#include "RedisPool.h"
#include "ServerStats.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

int64_t NowUnixSec() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

uint64_t ParseU64(const std::string &s) {
    return static_cast<uint64_t>(std::strtoull(s.c_str(), nullptr, 10));
}

int64_t ParseI64(const std::string &s) {
    return static_cast<int64_t>(std::strtoll(s.c_str(), nullptr, 10));
}

using namespace session_store_lua;

bool LocalFriendApplyQuota(uint64_t player_id) {
    const int per_min = FriendRatePerMinute();
    const int per_hour = FriendRatePerHour();
    const int per_day = FriendRatePerDay();
    static std::mutex mu;
    static std::unordered_map<uint64_t, std::vector<int64_t>> stamps;
    const int64_t now = NowUnixSec();
    std::lock_guard<std::mutex> lk(mu);
    if (stamps.size() > 10000 && stamps.find(player_id) == stamps.end())
        return false;
    auto &v = stamps[player_id];
    v.erase(std::remove_if(v.begin(), v.end(), [&](int64_t t) { return now - t >= 86400; }),
            v.end());
    int minute = 0;
    int hour = 0;
    for (int64_t t : v) {
        if (now - t < 60)
            ++minute;
        if (now - t < 3600)
            ++hour;
    }
    if (minute >= per_min || hour >= per_hour || static_cast<int>(v.size()) >= per_day)
        return false;
    v.push_back(now);
    return true;
}

bool ReplaceIdSet(RedisClient *lease, const std::string &key, const std::vector<uint64_t> &ids) {
    if (!lease)
        return false;
    if (!lease->Del(key))
        return false;
    bool any = false;
    for (uint64_t id : ids) {
        if (id == 0)
            continue;
        if (!lease->SAdd(key, std::to_string(id))) {
            lease->Del(key);
            return false;
        }
        any = true;
    }
    if (!any && !lease->SAdd(key, "0")) {
        lease->Del(key);
        return false;
    }
    if (!lease->Expire(key, 1800)) {
        lease->Del(key);
        return false;
    }
    return true;
}

bool ListIdSet(RedisClient *lease, const std::string &key, std::vector<uint64_t> *out) {
    if (!lease || !out)
        return false;
    out->clear();
    if (!lease->Exists(key))
        return false;
    std::vector<std::string> members;
    if (!lease->SMembers(key, &members))
        return false;
    for (const auto &m : members) {
        const uint64_t id = static_cast<uint64_t>(std::strtoull(m.c_str(), nullptr, 10));
        if (id != 0)
            out->push_back(id);
    }
    return true;
}

}  // namespace

bool SessionStore::ConsumeKeyedQuota(const std::string &key, int limit, int window_sec) {
    if (!available_ || key.empty() || limit <= 0)
        return false;
    IRedisPool &redis_pool_14 = RedisPool::Instance();
    auto lease = redis_pool_14.Acquire();
    if (!lease)
        return false;
    static const char *kLua =
        "local c=redis.call('INCR', KEYS[1]); if c==1 then redis.call('EXPIRE', KEYS[1], "
        "tonumber(ARGV[1])) end; return c";
    std::vector<std::string> out;
    if (!lease->Eval(kLua, {key}, {std::to_string(window_sec > 0 ? window_sec : 2)}, &out) ||
        out.empty())
        return false;
    return atoi(out[0].c_str()) <= limit;
}

bool SessionStore::ConsumeFriendApplyQuota(uint64_t player_id) {
    if (player_id == 0)
        return false;
    if (!available_)
        return LocalFriendApplyQuota(player_id);
    const int per_min = FriendRatePerMinute();
    const int per_hour = FriendRatePerHour();
    const int per_day = FriendRatePerDay();
    const std::string base = key_prefix_ + "friend:rate:" + std::to_string(player_id);
    if (!ConsumeKeyedQuota(base + ":m", per_min, 60))
        return false;
    if (!ConsumeKeyedQuota(base + ":h", per_hour, 3600))
        return false;
    if (!ConsumeKeyedQuota(base + ":d", per_day, 86400))
        return false;
    return true;
}

void SessionStore::SetFriendPresenceFn(FriendPresenceFn fn) { friend_presence_fn_ = fn; }

bool SessionStore::ReplaceFriendIdCache(uint64_t player_id,
                                        const std::vector<uint64_t> &friend_ids) {
    if (!available_ || player_id == 0)
        return false;
    IRedisPool &redis_pool_13 = RedisPool::Instance();
    auto lease = redis_pool_13.Acquire();
    if (!lease)
        return false;
    const std::string key = key_prefix_ + "friend:ids:" + std::to_string(player_id);
    auto wipe = [&]() { lease->Del(key); };
    if (!lease->Del(key)) {
        wipe();
        return false;
    }
    bool any = false;
    for (uint64_t id : friend_ids) {
        if (id == 0)
            continue;
        if (!lease->SAdd(key, std::to_string(id))) {
            wipe();
            return false;
        }
        any = true;
    }
    if (!any && !lease->SAdd(key, "0")) {
        wipe();
        return false;
    }
    if (!lease->Expire(key, 1800)) {
        wipe();
        return false;
    }
    return true;
}

void SessionStore::AddFriendIdCache(uint64_t player_id, uint64_t friend_id) {
    if (!available_ || player_id == 0 || friend_id == 0)
        return;
    IRedisPool &redis_pool_12 = RedisPool::Instance();
    auto lease = redis_pool_12.Acquire();
    if (!lease)
        return;
    const std::string key = key_prefix_ + "friend:ids:" + std::to_string(player_id);
    if (!lease->Exists(key))
        return;
    lease->SRem(key, "0");
    if (!lease->SAdd(key, std::to_string(friend_id)) || !lease->Expire(key, 1800))
        lease->Del(key);
}

void SessionStore::RemoveFriendIdCache(uint64_t player_id, uint64_t friend_id) {
    if (!available_ || player_id == 0 || friend_id == 0)
        return;
    IRedisPool &redis_pool_11 = RedisPool::Instance();
    auto lease = redis_pool_11.Acquire();
    if (!lease)
        return;
    const std::string key = key_prefix_ + "friend:ids:" + std::to_string(player_id);
    if (!lease->Exists(key))
        return;
    if (!lease->SRem(key, std::to_string(friend_id))) {
        lease->Del(key);
        return;
    }
    if (!lease->Exists(key))
        lease->SAdd(key, "0");
    if (!lease->Expire(key, 1800))
        lease->Del(key);
}

void SessionStore::RememberLastSeen(uint64_t player_id, int64_t unix_sec) {
    if (!available_ || player_id == 0 || unix_sec <= 0)
        return;
    IRedisPool &redis_pool_10 = RedisPool::Instance();
    auto lease = redis_pool_10.Acquire();
    if (!lease)
        return;
    static const char *kLua = "redis.call('SETEX', KEYS[1], ARGV[1], ARGV[2]) return 1";
    std::vector<std::string> reply;
    lease->Eval(kLua, {key_prefix_ + "friend:seen:" + std::to_string(player_id)},
                {"2592000", std::to_string(unix_sec)}, &reply);
}

bool SessionStore::BatchLastSeen(const std::vector<uint64_t> &player_ids,
                                 std::vector<int64_t> *out) {
    if (!out)
        return false;
    out->assign(player_ids.size(), 0);
    if (!available_ || player_ids.empty())
        return true;
    IRedisPool &redis_pool_9 = RedisPool::Instance();
    auto lease = redis_pool_9.Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys;
    keys.reserve(player_ids.size());
    for (uint64_t id : player_ids)
        keys.push_back(key_prefix_ + "friend:seen:" + std::to_string(id));
    static const char *kLua =
        "local r = {} for i=1,#KEYS do r[i] = redis.call('GET', KEYS[i]) or '' end return r";
    std::vector<std::string> reply;
    if (!lease->Eval(kLua, keys, {}, &reply) || reply.size() != player_ids.size())
        return false;
    for (size_t i = 0; i < reply.size(); ++i) {
        if (!reply[i].empty())
            (*out)[i] = static_cast<int64_t>(std::strtoll(reply[i].c_str(), nullptr, 10));
    }
    return true;
}

bool SessionStore::ListFriendIdsFromCache(uint64_t player_id, std::vector<uint64_t> *out) {
    if (!out || !available_ || player_id == 0)
        return false;
    out->clear();
    IRedisPool &redis_pool_8 = RedisPool::Instance();
    auto lease = redis_pool_8.Acquire();
    if (!lease)
        return false;
    const std::string key = key_prefix_ + "friend:ids:" + std::to_string(player_id);
    if (!lease->Exists(key))
        return false;
    std::vector<std::string> members;
    if (!lease->SMembers(key, &members))
        return false;
    for (const auto &m : members) {
        const uint64_t id = static_cast<uint64_t>(std::strtoull(m.c_str(), nullptr, 10));
        if (id != 0)
            out->push_back(id);
    }
    return true;
}

bool SessionStore::ListBlockedIdsFromCache(uint64_t player_id, std::vector<uint64_t> *out) {
    if (!out || !available_ || player_id == 0)
        return false;
    IRedisPool &redis_pool_7 = RedisPool::Instance();
    auto lease = redis_pool_7.Acquire();
    if (!lease)
        return false;
    return ListIdSet(lease.get(), key_prefix_ + "friend:block:" + std::to_string(player_id), out);
}

bool SessionStore::ReplaceBlockCache(uint64_t player_id, const std::vector<uint64_t> &blocked_ids) {
    if (!available_ || player_id == 0)
        return false;
    IRedisPool &redis_pool_6 = RedisPool::Instance();
    auto lease = redis_pool_6.Acquire();
    if (!lease)
        return false;
    return ReplaceIdSet(lease.get(), key_prefix_ + "friend:block:" + std::to_string(player_id),
                        blocked_ids);
}

void SessionStore::InvalidateBlockCache(uint64_t player_id) {
    if (!available_ || player_id == 0)
        return;
    IRedisPool &redis_pool_5 = RedisPool::Instance();
    auto lease = redis_pool_5.Acquire();
    if (!lease)
        return;
    lease->Del(key_prefix_ + "friend:block:" + std::to_string(player_id));
}

bool SessionStore::BatchOnlinePushTargets(const std::vector<uint64_t> &player_ids,
                                          std::vector<OnlinePushTarget> *out) {
    if (!out)
        return false;
    out->clear();
    if (!available_)
        return false;
    if (player_ids.empty())
        return true;
    IRedisPool &redis_pool_4 = RedisPool::Instance();
    auto lease = redis_pool_4.Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys;
    keys.reserve(player_ids.size());
    for (uint64_t id : player_ids)
        keys.push_back(SessionKey(id));
    std::vector<std::map<std::string, std::string>> rows;
    if (!lease->HGetAllMany(keys, &rows) || rows.size() != keys.size())
        return false;
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto &fields = rows[i];
        if (fields.empty())
            continue;
        const auto state_it = fields.find("state");
        const std::string state = state_it == fields.end() ? std::string() : state_it->second;
        if (StateFromString(state) != SessionState::Online)
            continue;
        OnlinePushTarget target;
        target.player_id = player_ids[i];
        const auto gw = fields.find("gatewayId");
        const auto sid = fields.find("sessionId");
        const auto fence = fields.find("token");
        const auto gen = fields.find("generation");
        if (gw != fields.end())
            target.gateway_id = gw->second;
        if (sid != fields.end())
            target.session_id = sid->second;
        if (fence != fields.end())
            target.fence_token = fence->second;
        if (gen != fields.end())
            target.generation = ParseU64(gen->second);
        if (target.gateway_id.empty() || target.session_id.empty())
            continue;
        out->push_back(std::move(target));
    }
    return true;
}

bool SessionStore::BatchQueryPublicPresence(const std::vector<uint64_t> &player_ids,
                                            std::vector<PublicPresence> *out) {
    if (!out)
        return false;
    out->assign(player_ids.size(), PublicPresence{});
    for (auto &p : *out)
        p.state = "offline";
    if (!available_ || player_ids.empty())
        return true;
    std::vector<std::string> keys;
    keys.reserve(player_ids.size());
    for (uint64_t id : player_ids)
        keys.push_back(SessionKey(id));
    IRedisPool &redis_pool_3 = RedisPool::Instance();
    auto lease = redis_pool_3.Acquire();
    if (!lease)
        return false;
    std::vector<std::map<std::string, std::string>> hashes;
    if (!lease->HGetAllMany(keys, &hashes) || hashes.size() != player_ids.size())
        return false;
    for (size_t i = 0; i < player_ids.size(); ++i) {
        const auto &fields = hashes[i];
        if (fields.empty())
            continue;
        SessionRecord rec;
        rec.token = fields.count("token") ? fields.at("token") : "";
        rec.login_time_sec = fields.count("loginTime") ? ParseI64(fields.at("loginTime")) : 0;
        rec.state = StateFromString(fields.count("state") ? fields.at("state") : "");
        rec.gamelogic_instance_id =
            fields.count("gamelogicInstanceId") ? fields.at("gamelogicInstanceId") : "";
        rec.map_instance_id =
            fields.count("mapInstanceId") ? ParseU64(fields.at("mapInstanceId")) : 0;
        rec.map_owner_epoch =
            fields.count("mapOwnerEpoch") ? ParseU64(fields.at("mapOwnerEpoch")) : 0;
        rec.disconnect_deadline_sec =
            fields.count("disconnectDeadline") ? ParseI64(fields.at("disconnectDeadline")) : 0;
        if (rec.state == SessionState::Disconnected && rec.disconnect_deadline_sec > 0 &&
            NowUnixSec() > rec.disconnect_deadline_sec) {
            continue;
        }
        if (rec.state == SessionState::Online)
            (*out)[i].state = "online";
        else if (rec.state == SessionState::Disconnected)
            (*out)[i].state = "disconnected";
        else
            continue;
        (*out)[i].map_instance_id = rec.map_instance_id;
        (*out)[i].gamelogic_instance_id = rec.gamelogic_instance_id;
        (*out)[i].map_owner_epoch = rec.map_owner_epoch;
        (*out)[i].last_online_unix = rec.login_time_sec;
    }
    return true;
}

bool SessionStore::ConsumeChatQuota(uint64_t player_id, int limit, int window_sec) {
    if (player_id == 0)
        return false;
    return ConsumeKeyedQuota(key_prefix_ + "chatrate:" + std::to_string(player_id), limit,
                             window_sec);
}

bool SessionStore::ConsumeNameQueryQuota(uint64_t player_id, int limit, int window_sec) {
    if (player_id == 0)
        return false;
    return ConsumeKeyedQuota(key_prefix_ + "namequery:" + std::to_string(player_id), limit,
                             window_sec);
}

uint64_t SessionStore::NextWorldChatMessageId() {
    if (!available_)
        return 0;
    IRedisPool &redis_pool_2 = RedisPool::Instance();
    auto lease = redis_pool_2.Acquire();
    if (!lease)
        return 0;
    int64_t n = 0;
    if (!lease->Incr(key_prefix_ + "chat:world:seq", &n) || n <= 0)
        return 0;
    return static_cast<uint64_t>(n);
}

bool SessionStore::QueryPublicOnlineState(uint64_t player_id, std::string *state) {
    if (!state)
        return false;
    *state = "offline";
    if (!available_ || player_id == 0)
        return true;
    SessionRecord rec;
    if (!LoadSession(player_id, &rec))
        return true;
    if (ExpireIfGraceElapsed(player_id, &rec))
        return true;
    if (rec.state == SessionState::Online)
        *state = "online";
    else if (rec.state == SessionState::Disconnected)
        *state = "disconnected";
    else
        *state = "offline";
    return true;
}

bool SessionStore::PeekSession(uint64_t player_id, SessionRecord *out) {
    if (!out || !available_ || player_id == 0)
        return false;
    if (!LoadSession(player_id, out))
        return false;
    ExpireIfGraceElapsed(player_id, out);
    return true;
}

bool SessionStore::QueryPublicPresence(uint64_t player_id, PublicPresence *out) {
    if (!out)
        return false;
    *out = PublicPresence{};
    out->state = "offline";
    if (!available_ || player_id == 0)
        return true;
    SessionRecord rec;
    if (!LoadSession(player_id, &rec))
        return true;
    if (ExpireIfGraceElapsed(player_id, &rec))
        return true;
    if (rec.state == SessionState::Online)
        out->state = "online";
    else if (rec.state == SessionState::Disconnected)
        out->state = "disconnected";
    else
        return true;
    out->map_instance_id = rec.map_instance_id;
    out->gamelogic_instance_id = rec.gamelogic_instance_id;
    out->map_owner_epoch = rec.map_owner_epoch;
    return true;
}

bool SessionStore::GetOnlinePushTarget(uint64_t player_id, OnlinePushTarget *out) {
    if (!out || !available_ || player_id == 0)
        return false;
    SessionRecord rec;
    if (!LoadSession(player_id, &rec))
        return false;
    // 推送热路径不做 grace CAS（Lua EVAL）；到期由 ExpireDueDisconnected 清扫。
    if (rec.state != SessionState::Online)
        return false;
    if (rec.gateway_id.empty() || rec.session_id.empty())
        return false;
    out->player_id = player_id;
    out->gateway_id = rec.gateway_id;
    out->session_id = rec.session_id;
    out->fence_token = rec.token;
    out->generation = rec.generation;
    return true;
}

bool SessionStore::ListOnlinePushTargets(std::vector<OnlinePushTarget> *out, size_t max_n) {
    if (!out)
        return false;
    out->clear();
    if (!available_)
        return false;
    std::vector<std::string> members;
    {
        IRedisPool &redis_pool_1 = RedisPool::Instance();
        auto lease = redis_pool_1.Acquire();
        if (!lease)
            return false;
        if (!lease->SMembers(OnlineSetKey(), &members))
            return false;
    }
    if (max_n == 0)
        max_n = 256;
    size_t n = 0;
    for (const auto &m : members) {
        if (n >= max_n)
            break;
        const uint64_t pid = static_cast<uint64_t>(std::strtoull(m.c_str(), nullptr, 10));
        if (pid == 0)
            continue;
        SessionRecord rec;
        if (!LoadSession(pid, &rec)) {
            UntrackOnline(pid);
            continue;
        }
        if (ExpireIfGraceElapsed(pid, &rec) || rec.state != SessionState::Online) {
            UntrackOnline(pid);
            continue;
        }
        if (rec.gateway_id.empty() || rec.session_id.empty())
            continue;
        OnlinePushTarget t;
        t.player_id = pid;
        t.gateway_id = rec.gateway_id;
        t.session_id = rec.session_id;
        t.fence_token = rec.token;
        t.generation = rec.generation;
        out->push_back(std::move(t));
        ++n;
    }
    return true;
}

