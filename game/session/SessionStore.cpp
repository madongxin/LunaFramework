#include "SessionFnLuaEmbed.h"
#include "ConfigLineTrim.h"
#include <utility>
/**
 * @file SessionStore.cpp
 * @brief SessionStore 实现：Redis Hash + Lua 脚本保证踢号/重连/切线的原子性。
 */

#include "SessionStore.h"
#include "LockWaitProbe.h"
#include "game.pb.h"

#include "ServerStats.h"

#include "HealthyLogicSnapshot.h"
#include "Logging.h"
#include "PlacementStore.h"
#include "RedisClient.h"
#include "RedisConfigPath.h"
#include "RedisPool.h"
#include "PublicError.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>
#include "FriendEnvConfig.h"
#include "SessionStoreLua.h"

namespace {

int64_t NowUnixSec() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

std::string Trim(std::string s) { return ConfigLineTrim(std::move(s)); }

bool ParseConfig(const std::string &path, std::string *host, int *port, std::string *password,
                 int *ttl, int *long_ttl, int *grace, int *pool_size, std::string *key_prefix) {
    std::ifstream in(path);
    if (!in)
        return false;
    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#')
            continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = Trim(line.substr(0, eq));
        const std::string val = Trim(line.substr(eq + 1));
        if (key == "ip")
            *host = val;
        else if (key == "port")
            *port = std::atoi(val.c_str());
        else if (key == "password")
            *password = val;
        else if (key == "session_ttl_sec")
            *ttl = std::atoi(val.c_str());
        else if (key == "session_ttl_long_sec")
            *long_ttl = std::atoi(val.c_str());
        else if (key == "session_grace_sec")
            *grace = std::atoi(val.c_str());
        else if (key == "redis_pool_size")
            *pool_size = std::atoi(val.c_str());
        else if (key == "key_prefix" && key_prefix)
            *key_prefix = val;
    }
    return true;
}

using namespace session_store_lua;

uint64_t ParseU64(const std::string &s) {
    return static_cast<uint64_t>(std::strtoull(s.c_str(), nullptr, 10));
}

int64_t ParseI64(const std::string &s) {
    return static_cast<int64_t>(std::strtoll(s.c_str(), nullptr, 10));
}

}  // namespace

/** 进程内单例；真正权威在 Redis，多 session 进程共享同一 key_prefix。 */
SessionStore &SessionStore::Instance() {
    static SessionStore g;
    return g;
}

std::string SessionStore::StateToString(SessionState s) {
    switch (s) {
    case SessionState::Online:
        return "ONLINE";
    case SessionState::Disconnected:
        return "DISCONNECTED";
    case SessionState::Closing:
        return "CLOSING";
    default:
        return "OFFLINE";
    }
}

SessionState SessionStore::StateFromString(const std::string &s) {
    if (s == "ONLINE")
        return SessionState::Online;
    if (s == "DISCONNECTED")
        return SessionState::Disconnected;
    if (s == "CLOSING")
        return SessionState::Closing;
    return SessionState::Offline;
}

// ---------------------------------------------------------------------------
// 配置 / key 工具 / 幂等操作元数据
// ---------------------------------------------------------------------------
bool SessionStore::InitFromConfig() {
    const std::string &path = RedisConfigPath::RedisCnf();
    std::string host = "127.0.0.1";
    int port = 6379;
    std::string password;
    int ttl = 7200;
    int long_ttl = 86400;
    int grace = 45;
    int pool_size = 8;
    std::string key_prefix = key_prefix_;
    if (!ParseConfig(path, &host, &port, &password, &ttl, &long_ttl, &grace, &pool_size,
                     &key_prefix)) {
        LOG_ERROR << "SessionStore: cannot read " << path;
        available_ = false;
        return false;
    }
    if (ttl > 0)
        default_ttl_sec_ = ttl;
    if (long_ttl > 0)
        long_ttl_sec_ = long_ttl;
    if (grace > 0)
        grace_sec_ = grace;
    if (pool_size > 0)
        pool_size_ = pool_size;
    if (!key_prefix.empty()) {
        if (key_prefix.back() != ':')
            key_prefix.push_back(':');
        key_prefix_ = key_prefix;
    }
    IRedisPool &redis_pool_14 = RedisPool::Instance();
    if (!redis_pool_14.Init(host, port, password, pool_size_)) {
        LOG_ERROR << "SessionStore: RedisPool init failed " << host << ":" << port;
        available_ = false;
        return false;
    }
    available_ = true;
    LOG_INFO << "SessionStore: Redis ok " << host << ":" << port << " pool=" << pool_size_
             << " prefix=" << key_prefix_ << " default_ttl_sec=" << default_ttl_sec_
             << " grace_sec=" << grace_sec_;
    return true;
}

std::string SessionStore::SessionKey(uint64_t player_id) const {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%ssession:%llu", key_prefix_.c_str(),
                  static_cast<unsigned long long>(player_id));
    return buf;
}

std::string SessionStore::OpKey(const std::string &operation_id) const {
    return key_prefix_ + "sessop:" + operation_id;
}

std::string SessionStore::ReconnectPendingKey(const std::string &operation_id) const {
    return key_prefix_ + "reconnect:pending:" + operation_id;
}

namespace {

std::string SanitizeOpField(std::string s) {
    for (char &c : s) {
        if (c == '|')
            c = ' ';
    }
    return s;
}

std::string PackOpResult(const std::string &kind, const AcquireSessionResult &r) {
    std::ostringstream oss;
    oss << "DONE|" << SanitizeOpField(kind) << '|' << (r.ok ? '1' : '0') << '|'
        << SanitizeOpField(r.message) << '|' << SanitizeOpField(r.error_code) << '|'
        << SanitizeOpField(r.session_id) << '|' << SanitizeOpField(r.fence_token) << '|'
        << r.generation << '|' << SanitizeOpField(r.gamelogic_instance_id) << '|'
        << r.map_instance_id << '|' << r.map_owner_epoch << '|' << r.route_version << '|'
        << (r.kicked_previous ? '1' : '0') << '|' << r.login_time_sec << '|' << r.server_id << '|'
        << SanitizeOpField(r.previous_gateway_instance_id) << '|'
        << SanitizeOpField(r.previous_session_id) << '|' << r.previous_generation << '|'
        << SanitizeOpField(r.previous_fence_token) << '|' << SanitizeOpField(r.previous_device_id)
        << '|' << SanitizeOpField(r.previous_gamelogic_instance_id) << '|'
        << r.previous_map_instance_id << '|' << r.previous_map_owner_epoch << '|'
        << r.previous_route_version << '|' << r.previous_server_id << '|'
        << r.previous_login_time_sec;
    return oss.str();
}

uint64_t OpParseU64(const std::string &s) {
    return static_cast<uint64_t>(std::strtoull(s.c_str(), nullptr, 10));
}

int64_t OpParseI64(const std::string &s) {
    return static_cast<int64_t>(std::strtoll(s.c_str(), nullptr, 10));
}

bool UnpackOpResult(const std::string &packed, std::string *kind, AcquireSessionResult *out) {
    if (!out || packed.size() < 6 || packed.compare(0, 5, "DONE|") != 0)
        return false;
    std::vector<std::string> parts;
    std::string cur;
    for (size_t i = 5; i < packed.size(); ++i) {
        if (packed[i] == '|') {
            parts.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(packed[i]);
        }
    }
    parts.push_back(cur);
    if (parts.size() < 14)
        return false;
    if (kind)
        *kind = parts[0];
    *out = AcquireSessionResult{};
    out->ok = parts[1] == "1";
    out->message = parts[2];
    out->error_code = parts[3];
    out->session_id = parts[4];
    out->fence_token = parts[5];
    out->generation = OpParseU64(parts[6]);
    out->gamelogic_instance_id = parts[7];
    out->map_instance_id = OpParseU64(parts[8]);
    out->map_owner_epoch = OpParseU64(parts[9]);
    out->route_version = OpParseU64(parts[10]);
    out->kicked_previous = parts[11] == "1";
    out->login_time_sec = OpParseI64(parts[12]);
    out->server_id = static_cast<uint32_t>(OpParseU64(parts[13]));
    if (parts.size() >= 24) {
        out->previous_gateway_instance_id = parts[14];
        out->previous_session_id = parts[15];
        out->previous_generation = OpParseU64(parts[16]);
        out->previous_fence_token = parts[17];
        out->previous_device_id = parts[18];
        out->previous_gamelogic_instance_id = parts[19];
        out->previous_map_instance_id = OpParseU64(parts[20]);
        out->previous_map_owner_epoch = OpParseU64(parts[21]);
        out->previous_route_version = OpParseU64(parts[22]);
        out->previous_server_id = static_cast<uint32_t>(OpParseU64(parts[23]));
        out->previous_login_time_sec = OpParseI64(parts[24]);
    }
    return true;
}

}  // namespace

bool SessionStore::LoadOperationResult(const std::string &operation_id, SessionOpStatus *status,
                                       std::string *op_kind, AcquireSessionResult *out) {
    if (!available_ || operation_id.empty() || !status)
        return false;
    IRedisPool &redis_pool_13 = RedisPool::Instance();
    auto lease = redis_pool_13.Acquire();
    if (!lease)
        return false;
    std::map<std::string, std::string> ignore;
    (void)ignore;
    // GET via Eval for simplicity (RedisClient has no Get)
    std::vector<std::string> keys{OpKey(operation_id)};
    std::vector<std::string> args;
    std::vector<std::string> reply;
    const char *get_lua = "return {redis.call('GET', KEYS[1]) or ''}";
    if (!lease->Eval(get_lua, keys, args, &reply) || reply.empty())
        return false;
    const std::string &v = reply[0];
    if (v.empty()) {
        *status = SessionOpStatus::NotFound;
        return true;
    }
    if (v == "PENDING") {
        *status = SessionOpStatus::Pending;
        return true;
    }
    AcquireSessionResult tmp;
    std::string kind;
    if (!UnpackOpResult(v, &kind, &tmp)) {
        *status = SessionOpStatus::NotFound;
        return false;
    }
    *status = SessionOpStatus::Done;
    if (op_kind)
        *op_kind = kind;
    if (out)
        *out = tmp;
    return true;
}

SessionStore::OpBegin SessionStore::BeginOperation(const std::string &operation_id,
                                                   AcquireSessionResult *cached,
                                                   std::string *op_kind_out, std::string *err) {
    if (operation_id.empty())
        return OpBegin::Execute;
    IRedisPool &redis_pool_12 = RedisPool::Instance();
    auto lease = redis_pool_12.Acquire();
    if (!lease) {
        if (err)
            *err = "redis pool exhausted";
        return OpBegin::Error;
    }
    std::vector<std::string> keys{OpKey(operation_id)};
    std::vector<std::string> args{"120"};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaOpBegin, keys, args, &reply) || reply.empty()) {
        if (err)
            *err = "op begin lua failed";
        return OpBegin::Error;
    }
    if (reply[0] == "EXECUTE")
        return OpBegin::Execute;
    if (reply[0] == "DONE" && reply.size() > 1) {
        std::string kind;
        if (cached && UnpackOpResult(reply[1], &kind, cached)) {
            if (op_kind_out)
                *op_kind_out = kind;
            return OpBegin::Done;
        }
        if (err)
            *err = "bad cached op payload";
        return OpBegin::Error;
    }
    return OpBegin::Pending;
}

bool SessionStore::CompleteOperation(const std::string &operation_id, const std::string &op_kind,
                                     const AcquireSessionResult &result) {
    if (operation_id.empty() || !result.ok)
        return AbortOperation(operation_id);
    IRedisPool &redis_pool_11 = RedisPool::Instance();
    auto lease = redis_pool_11.Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys{OpKey(operation_id)};
    std::vector<std::string> args{PackOpResult(op_kind, result), "86400"};
    std::vector<std::string> reply;
    return lease->Eval(kLuaOpComplete, keys, args, &reply) && !reply.empty() && reply[0] == "1";
}

bool SessionStore::AbortOperation(const std::string &operation_id) {
    if (operation_id.empty())
        return true;
    IRedisPool &redis_pool_10 = RedisPool::Instance();
    auto lease = redis_pool_10.Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys{OpKey(operation_id)};
    std::vector<std::string> args;
    std::vector<std::string> reply;
    return lease->Eval(kLuaOpAbort, keys, args, &reply);
}

bool SessionStore::GetSessionOperation(const std::string &operation_id, SessionOpStatus *status,
                                       std::string *op_kind, AcquireSessionResult *out) {
    if (!LoadOperationResult(operation_id, status, op_kind, out))
        return false;
    if (!status || *status != SessionOpStatus::NotFound)
        return true;
    // 重连候选键带 TTL。键还在说明 Prepare 未过期，结果尚未 Commit，返回 Pending。
    // 键被 EXPIRE 删掉之后返回 NotFound，调用方按 Abort 处理。
    IRedisPool &redis_pool_9 = RedisPool::Instance();
    auto lease = redis_pool_9.Acquire();
    if (!lease)
        return false;
    std::vector<std::string> reply;
    const char *lua = "return {redis.call('EXISTS', KEYS[1])}";
    if (!lease->Eval(lua, {ReconnectPendingKey(operation_id)}, {}, &reply) || reply.empty()) {
        ServerStats::redis_lua_errors.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (reply[0] != "0")
        *status = SessionOpStatus::Pending;
    return true;
}

// 会话生命周期的方法体在 SessionStoreLifecycle.cpp。声明仍在 SessionStore。

bool SessionStore::ExpireIfGraceElapsed(uint64_t player_id, SessionRecord *rec) {
    if (!rec || rec->state != SessionState::Disconnected)
        return false;
    if (rec->disconnect_deadline_sec > 0 && NowUnixSec() <= rec->disconnect_deadline_sec)
        return false;
    if (grace_after_load_hook_)
        grace_after_load_hook_();
    IRedisPool &redis_pool_8 = RedisPool::Instance();
    auto lease = redis_pool_8.Acquire();
    if (!lease) {
        LOG_WARN << "SessionStore: grace CAS redis unavailable player_id=" << player_id;
        return false;
    }
    const char *lua = kSessionGraceExpireLua;
    std::vector<std::string> keys{SessionKey(player_id)};
    std::vector<std::string> args{rec->session_id, rec->token, std::to_string(rec->generation),
                                  std::to_string(rec->disconnect_deadline_sec),
                                  std::to_string(NowUnixSec())};
    std::vector<std::string> reply;
    if (!lease->Eval(lua, keys, args, &reply) || reply.empty()) {
        LOG_WARN << "SessionStore: grace CAS lua failed player_id=" << player_id;
        return false;
    }
    const std::string &code = reply[0];
    if (code == "EXPIRED_AND_DELETED") {
        rec->state = SessionState::Offline;
        lease = RedisPool::Lease();
        IPlacementStore &placement_1 = PlacementStore::Instance();
        placement_1.ReleaseByPlayer(player_id);
        UntrackOnline(player_id);
        ClearGraceIndex(player_id);
        LOG_INFO << "SessionStore: grace elapsed player_id=" << player_id << " -> OFFLINE";
        ServerStats::session_grace_expire.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (code == "STALE_SNAPSHOT") {
        SessionRecord fresh;
        if (LoadSession(player_id, &fresh))
            *rec = fresh;
        return false;
    }
    if (code == "NOT_FOUND") {
        rec->state = SessionState::Offline;
        lease = RedisPool::Lease();
        UntrackOnline(player_id);
        return true;
    }
    return false;
}

bool SessionStore::ForceExpireGraceFromStaleLocalForTest(uint64_t player_id) {
    SessionRecord rec;
    if (!LoadSession(player_id, &rec))
        return false;
    rec.disconnect_deadline_sec = 1;
    return ExpireIfGraceElapsed(player_id, &rec);
}

void SessionStore::SetLogicInstanceIds(std::vector<std::string> ids, bool publish_snapshot) {
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        logic_instance_ids_ = std::move(ids);
    }
    if (publish_snapshot) {
        auto snap = std::make_shared<HealthyLogicSnapshot>();
        snap->source = HealthyLogicSnapshot::Source::kStatic;
        snap->instance_ids = LogicInstanceIds();
        snap->state = snap->instance_ids.empty() ? HealthyLogicSnapshot::State::kEmpty
                                                 : HealthyLogicSnapshot::State::kBootstrap;
        HealthyLogicSnapshotStore::Instance().Publish(snap);
    }
}

std::vector<std::string> SessionStore::LogicInstanceIds() const {
    luna::base::LockWaitProbe probe("session_cfg_mu");
    std::lock_guard<std::mutex> lk(cfg_mu_);
    return logic_instance_ids_;
}

// 重连事务的方法体在 SessionStoreReconnect.cpp。声明仍在 SessionStore。






// ---------------------------------------------------------------------------
// Kick。Bind / MarkDisconnected / Logout / Validate 在 SessionStoreLifecycle.cpp。
// ---------------------------------------------------------------------------


// 顶号的方法体在 SessionStoreKick.cpp。声明仍在 SessionStore。


bool SessionStore::InvalidateOperation(const std::string &operation_id) {
    if (!available_ || operation_id.empty())
        return false;
    IRedisPool &redis_pool_7 = RedisPool::Instance();
    auto lease = redis_pool_7.Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys{OpKey(operation_id)};
    std::vector<std::string> args;
    std::vector<std::string> reply;
    return lease->Eval(kLuaOpInvalidate, keys, args, &reply) && !reply.empty() && reply[0] == "1";
}

// RestorePreviousSession / UpdatePlayerRoute / GetPlayerRoute 在 SessionStoreRoute.cpp。



bool SessionStore::IsPlayerOnline(uint64_t player_id) {
    if (!available_ || player_id == 0)
        return false;
    SessionRecord rec;
    if (!LoadSession(player_id, &rec))
        return false;
    if (ExpireIfGraceElapsed(player_id, &rec))
        return false;
    return rec.state == SessionState::Online;
}


// ---------------------------------------------------------------------------
// 路由更新与玩家切线（Begin/Commit/Abort Transfer）
// ---------------------------------------------------------------------------

// 切线 Begin/Commit/Abort 的方法体在 SessionStoreKick.cpp。声明仍在 SessionStore。




bool SessionStore::ValidateToken(uint64_t player_id, const std::string &token, std::string *err) {
    if (!available_) {
        if (err)
            *err = "redis unavailable";
        return false;
    }
    if (token.empty()) {
        if (err)
            *err = "session_token required";
        return false;
    }
    SessionRecord rec;
    if (!LoadSession(player_id, &rec)) {
        if (err)
            *err = "not logged in";
        return false;
    }
    if (ExpireIfGraceElapsed(player_id, &rec)) {
        if (err)
            *err = "session expired";
        return false;
    }
    if (rec.state != SessionState::Online) {
        if (err)
            *err = "session not ONLINE (disconnected or closing)";
        return false;
    }
    if (rec.token != token) {
        ServerStats::session_fence_reject.fetch_add(1, std::memory_order_relaxed);
        if (err)
            *err = "invalid session token";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// 在线集合 / 宽限索引 / Session 定时过期与对账
// ---------------------------------------------------------------------------
std::string SessionStore::OnlineSetKey() const { return key_prefix_ + "online:players"; }

int64_t SessionStore::OnlinePlayerCount() {
    if (!available_)
        return 0;
    // /metrics 高频刮取：禁止每次 SMEMBERS+逐成员 HGET（600 人时把 Session 打满）。
    // 热路径用 SCARD；对账最多 2s 一次。
    static std::mutex cache_mu;
    static int64_t cached = 0;
    static int64_t last_reconcile_ms = 0;
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
    {
        std::lock_guard<std::mutex> lk(cache_mu);
        if (last_reconcile_ms != 0 && now_ms - last_reconcile_ms < 2000)
            return cached;
    }
    IRedisPool &redis_pool_6 = RedisPool::Instance();
    auto lease = redis_pool_6.Acquire();
    if (!lease)
        return 0;
    int64_t scard = 0;
    if (!lease->SCard(OnlineSetKey(), &scard))
        scard = 0;
    lease = RedisPool::Lease();
    int64_t n = scard < 0 ? 0 : scard;
    // 低频轻量对账：最多扫 64 个成员，避免 metrics 路径 O(N) Redis。
    static const char *kLua = kSessionOnlineReconcileLua;
    {
        IRedisPool &redis_pool_5 = RedisPool::Instance();
        auto lease2 = redis_pool_5.Acquire();
        if (lease2) {
            std::vector<std::string> reply;
            if (lease2->Eval(kLua, {OnlineSetKey()}, {key_prefix_, "64"}, &reply) &&
                !reply.empty()) {
                const int64_t cleaned = ParseI64(reply[0]);
                if (cleaned >= 0)
                    n = cleaned;
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(cache_mu);
        cached = n;
        last_reconcile_ms = now_ms;
    }
    return n;
}

void SessionStore::TrackOnline(uint64_t player_id) {
    if (!available_ || player_id == 0)
        return;
    IRedisPool &redis_pool_4 = RedisPool::Instance();
    auto lease = redis_pool_4.Acquire();
    if (!lease)
        return;
    (void)lease->SAdd(OnlineSetKey(), std::to_string(player_id));
    lease = RedisPool::Lease();
    ClearGraceIndex(player_id);
}

std::string SessionStore::GraceIndexKey() const { return key_prefix_ + "session:grace"; }

std::string SessionStore::TransferDeadlineKey() const { return key_prefix_ + "transfer:deadlines"; }

void SessionStore::IndexGraceDeadline(uint64_t player_id, int64_t deadline_unix) {
    if (!available_ || player_id == 0)
        return;
    IRedisPool &redis_pool_3 = RedisPool::Instance();
    auto lease = redis_pool_3.Acquire();
    if (!lease)
        return;
    std::vector<std::string> out;
    (void)lease->Eval("redis.call('ZADD', KEYS[1], ARGV[1], ARGV[2]) return {'1'}",
                      {GraceIndexKey()}, {std::to_string(deadline_unix), std::to_string(player_id)},
                      &out);
}

void SessionStore::ClearGraceIndex(uint64_t player_id) {
    if (!available_ || player_id == 0)
        return;
    IRedisPool &redis_pool_2 = RedisPool::Instance();
    auto lease = redis_pool_2.Acquire();
    if (!lease)
        return;
    std::vector<std::string> out;
    (void)lease->Eval("redis.call('ZREM', KEYS[1], ARGV[1]) return {'1'}", {GraceIndexKey()},
                      {std::to_string(player_id)}, &out);
}

// 清扫的方法体在 SessionStoreSweep.cpp。声明仍在 SessionStore。





void SessionStore::UntrackOnline(uint64_t player_id) {
    if (!available_ || player_id == 0)
        return;
    IRedisPool &redis_pool_1 = RedisPool::Instance();
    auto lease = redis_pool_1.Acquire();
    if (!lease)
        return;
    (void)lease->SRem(OnlineSetKey(), std::to_string(player_id));
}

// ---------------------------------------------------------------------------
// 配额、好友/屏蔽缓存、公网 presence、推送目标批量查询
// ---------------------------------------------------------------------------
// 配额、好友缓存和在线推送在 SessionStoreSocial.cpp。


luna::base::Status SessionStore::AcquireSessionStatus(const AcquireSessionInput &in,
                                                     AcquireSessionResult *out) {
    AcquireSessionResult local;
    AcquireSessionResult *dst = out ? out : &local;
    const bool ok = AcquireSession(in, dst);
    if (ok && dst->ok)
        return luna::base::Status::Ok();
    const std::string code = dst->error_code.empty() ? gameproto::kErrInternal : dst->error_code;
    return luna::base::Status::FromPublic(code, dst->message, gameproto::ErrorCodeRetryable(code),
                                          "session");
}
