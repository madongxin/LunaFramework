/**
 * @file SessionStoreSocial.cpp
 * @brief SessionStore 社交与在线查询扩展：限流配额、好友/拉黑旁路缓存、最近在线时间、公网存在感与推送目标查询。
 *
 * 关键约定：
 * - 旁路缓存（friend:ids:* / friend:block:*）使用哨兵成员 "0" 表示“已知为空集”，
 *   以区分“缓存未命中（key 不存在，需回源 GameDB）”与“命中但列表为空”。
 * - 任何公网可见查询（QueryPublicOnlineState / QueryPublicPresence / BatchQueryPublicPresence）
 *   严禁泄漏内部 fence_token。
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

/** 返回当前 Unix 秒级时间戳。 */
int64_t NowUnixSec() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

/** 将十进制字符串宽松解析为 uint64_t。 */
uint64_t ParseU64(const std::string &s) {
    return static_cast<uint64_t>(std::strtoull(s.c_str(), nullptr, 10));
}

/** 将十进制字符串宽松解析为 int64_t。 */
int64_t ParseI64(const std::string &s) {
    return static_cast<int64_t>(std::strtoll(s.c_str(), nullptr, 10));
}

using namespace session_store_lua;

/**
 * @brief Redis 不可用时的进程内降级好友申请限流（按分钟/小时/天三级滑动时间窗）。
 *
 * 限制跟踪玩家数上限 10000，防止内存无限增长。
 */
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

/**
 * @brief 用新的 uint64_t ID 集合覆盖 Redis SET 缓存（TTL=1800s）。
 *
 * 空集合写入哨兵 "0" 标记“已缓存空集”；中途任意一步失败则直接 DEL key，避免残缺集合污染缓存。
 */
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
    // 空集写哨兵 "0"，避免下次读取误判为缓存未命中而反复穿透 DB。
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

/**
 * @brief 读取 Redis SET ID 旁路缓存（自动过滤哨兵 "0"）。
 *
 * @return key 存在且读取成功返回 true（已知空集返回 true 且 out 为空）；未命中或出错返回 false。
 */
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

// ---------------------------------------------------------------------------
// 限流配额（Redis 固定时间窗 INCR + EXPIRE）
// ---------------------------------------------------------------------------

/** 通用 Redis 固定窗口计数限流：首次递增时设置过期时间 window_sec，计数 <= limit 返回 true。 */
bool SessionStore::ConsumeKeyedQuota(const std::string &key, int limit, int window_sec) {
    if (!available_ || key.empty() || limit <= 0)
        return false;
    auto lease = RedisPool::Instance().Acquire();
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

/** 好友申请三级限流（分钟/小时/天）；Redis 不可用时自动降级到本机滑动窗。 */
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

/** 注册玩家上线/下线时的好友存在感扇出回调（由 FriendService 在启动期注入）。 */
void SessionStore::SetFriendPresenceFn(FriendPresenceFn fn) { friend_presence_fn_ = fn; }

// ---------------------------------------------------------------------------
// 好友 / 拉黑 / 最近在线时间旁路缓存
// ---------------------------------------------------------------------------

/** 全量替换玩家好友 ID 旁路缓存（TTL=1800s，空集写哨兵 "0"，失败删键防残缺）。 */
bool SessionStore::ReplaceFriendIdCache(uint64_t player_id,
                                        const std::vector<uint64_t> &friend_ids) {
    if (!available_ || player_id == 0)
        return false;
    auto lease = RedisPool::Instance().Acquire();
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

/** 仅当好友旁路缓存已存在时增量追加 friend_id（移除空集哨兵 "0" 并续期；失败则删键失效）。 */
void SessionStore::AddFriendIdCache(uint64_t player_id, uint64_t friend_id) {
    if (!available_ || player_id == 0 || friend_id == 0)
        return;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return;
    const std::string key = key_prefix_ + "friend:ids:" + std::to_string(player_id);
    if (!lease->Exists(key))
        return;
    lease->SRem(key, "0");
    if (!lease->SAdd(key, std::to_string(friend_id)) || !lease->Expire(key, 1800))
        lease->Del(key);
}

/** 仅当好友旁路缓存已存在时增量摘除 friend_id（若摘空则补回哨兵 "0" 维持空集命中语义）。 */
void SessionStore::RemoveFriendIdCache(uint64_t player_id, uint64_t friend_id) {
    if (!available_ || player_id == 0 || friend_id == 0)
        return;
    auto lease = RedisPool::Instance().Acquire();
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

/** 记录玩家最近在线时间戳（TTL=30 天 / 2592000s），供好友列表离线展示。 */
void SessionStore::RememberLastSeen(uint64_t player_id, int64_t unix_sec) {
    if (!available_ || player_id == 0 || unix_sec <= 0)
        return;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return;
    static const char *kLua = "redis.call('SETEX', KEYS[1], ARGV[1], ARGV[2]) return 1";
    std::vector<std::string> reply;
    lease->Eval(kLua, {key_prefix_ + "friend:seen:" + std::to_string(player_id)},
                {"2592000", std::to_string(unix_sec)}, &reply);
}

/** 一次 Lua 批量读取多名玩家的最近在线时间戳（未命中项填 0）。 */
bool SessionStore::BatchLastSeen(const std::vector<uint64_t> &player_ids,
                                 std::vector<int64_t> *out) {
    if (!out)
        return false;
    out->assign(player_ids.size(), 0);
    if (!available_ || player_ids.empty())
        return true;
    auto lease = RedisPool::Instance().Acquire();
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

/** 读取好友 ID 旁路缓存；key 不存在返回 false（调用方需回源 GameDB）。 */
bool SessionStore::ListFriendIdsFromCache(uint64_t player_id, std::vector<uint64_t> *out) {
    if (!out || !available_ || player_id == 0)
        return false;
    out->clear();
    auto lease = RedisPool::Instance().Acquire();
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

/** 读取拉黑列表旁路缓存（friend:block:{id}）。 */
bool SessionStore::ListBlockedIdsFromCache(uint64_t player_id, std::vector<uint64_t> *out) {
    if (!out || !available_ || player_id == 0)
        return false;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return false;
    return ListIdSet(lease.get(), key_prefix_ + "friend:block:" + std::to_string(player_id), out);
}

/** 全量替换拉黑列表旁路缓存（含空集哨兵）。 */
bool SessionStore::ReplaceBlockCache(uint64_t player_id, const std::vector<uint64_t> &blocked_ids) {
    if (!available_ || player_id == 0)
        return false;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return false;
    return ReplaceIdSet(lease.get(), key_prefix_ + "friend:block:" + std::to_string(player_id),
                        blocked_ids);
}

/** 删除拉黑列表旁路缓存，强制下次读取回源 GameDB。 */
void SessionStore::InvalidateBlockCache(uint64_t player_id) {
    if (!available_ || player_id == 0)
        return;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return;
    lease->Del(key_prefix_ + "friend:block:" + std::to_string(player_id));
}

// ---------------------------------------------------------------------------
// 批量/单点推送目标与公网存在感（Presence）查询
// ---------------------------------------------------------------------------

/**
 * @brief 批量获取处于 ONLINE 且已绑定 gateway/session 的内部推送目标（单次 HGetAllMany 管道查询）。
 *
 * 用于好友上线/下线通知等扇出场景，避免逐个玩家调用 PeekSession 放大 Redis RTT。
 */
bool SessionStore::BatchOnlinePushTargets(const std::vector<uint64_t> &player_ids,
                                          std::vector<OnlinePushTarget> *out) {
    if (!out)
        return false;
    out->clear();
    if (!available_)
        return false;
    if (player_ids.empty())
        return true;
    auto lease = RedisPool::Instance().Acquire();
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

/**
 * @brief 批量查询玩家公网存在感（online / disconnected / offline 及所在地图/Logic 摘要）。
 *
 * 与 player_ids 等长输出；已过宽限截止时间的 DISCONNECTED 会话直接按 offline 返回（不触发写路径）。
 */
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
    auto lease = RedisPool::Instance().Acquire();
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
        // 宽限已过但尚未被扫表删除的记录直接视作 offline。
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

/** 聊天发送限流配额检查。 */
bool SessionStore::ConsumeChatQuota(uint64_t player_id, int limit, int window_sec) {
    if (player_id == 0)
        return false;
    return ConsumeKeyedQuota(key_prefix_ + "chatrate:" + std::to_string(player_id), limit,
                             window_sec);
}

/** 按名字查人限流配额检查。 */
bool SessionStore::ConsumeNameQueryQuota(uint64_t player_id, int limit, int window_sec) {
    if (player_id == 0)
        return false;
    return ConsumeKeyedQuota(key_prefix_ + "namequery:" + std::to_string(player_id), limit,
                             window_sec);
}

/** 分配全局单调递增的世界聊天消息 ID（Redis INCR）。 */
uint64_t SessionStore::NextWorldChatMessageId() {
    if (!available_)
        return 0;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return 0;
    int64_t n = 0;
    if (!lease->Incr(key_prefix_ + "chat:world:seq", &n) || n <= 0)
        return 0;
    return static_cast<uint64_t>(n);
}

/** 单点查询公网在线态（"online" / "disconnected" / "offline"），超期宽限会触发惰性清理。 */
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

/** 内部无 fence 读取完整会话记录（含 token，严禁直接返回给公网客户端）。 */
bool SessionStore::PeekSession(uint64_t player_id, SessionRecord *out) {
    if (!out || !available_ || player_id == 0)
        return false;
    if (!LoadSession(player_id, out))
        return false;
    ExpireIfGraceElapsed(player_id, out);
    return true;
}

/** 单点查询公网存在感摘要（在线态 + 所在地图与 Logic 节点）。 */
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

/** 单点获取 ONLINE 玩家的推送路由目标（推送热路径跳过 grace CAS 以降低延迟）。 */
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

/**
 * @brief 枚举 online:players 中的在线推送目标（最多返回 max_n 条，用于世界聊天等广播场景）。
 *
 * 扫描过程中顺带剔除已失效或非 ONLINE 的脏成员（UntrackOnline）。
 */
bool SessionStore::ListOnlinePushTargets(std::vector<OnlinePushTarget> *out, size_t max_n) {
    if (!out)
        return false;
    out->clear();
    if (!available_)
        return false;
    std::vector<std::string> members;
    // 先释放 SMembers 占用的连接，再逐条 LoadSession / UntrackOnline，避免嵌套借池。
    {
        auto lease = RedisPool::Instance().Acquire();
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

