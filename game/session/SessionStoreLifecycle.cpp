/**
 * @file SessionStoreLifecycle.cpp
 * @brief SessionStore 会话生命周期管理：加载、创建/顶号、连接绑定、断线宽限、校验、在线查询与主动登出。
 *
 * 设计要点：
 * - 所有会修改权威会话状态的写操作（Acquire / BindConnection / MarkDisconnected / Logout）
 *   均通过 Redis Lua 脚本执行原子 CAS，不依赖进程内锁保证跨实例一致性。
 * - MarkDisconnected ≠ Logout：前者转入 DISCONNECTED 并写入宽限期索引，保留重连机会；
 *   后者直接删除会话、释放地图占位并清理在线与宽限索引。
 * - 从 RedisPool 借出的连接租约（lease）必须在调用其他同样借池的方法（如 TrackOnline /
 *   UntrackOnline / PlacementStore::ReleaseByPlayer）之前提前释放，防止连接池嵌套借用死锁。
 */

#include "SessionStoreLifecycle.h"

#include "SessionStore.h"
#include "SessionStoreLua.h"
#include "game.pb.h"

#include "HealthyLogicSnapshot.h"
#include "Logging.h"
#include "PlacementStore.h"
#include "RedisPool.h"
#include "SecureRandom.h"
#include "ServerStats.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

/** 返回当前 Unix 时间戳（秒），用于登录时间、宽限截止时间与 Redis Lua 判定。 */
int64_t NowUnixSec() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

/** 生成长度为 n 字节的加密安全随机十六进制串（返回字符串长度为 2*n），失败返回空串。 */
std::string GenHex(size_t n) {
    std::string s;
    if (!SecureRandom::Hex(n, &s))
        return {};
    return s;
}

using namespace session_store_lua;

/** 将十进制字符串宽松解析为 uint64_t（空串/非法串返回 0）。 */
uint64_t ParseU64(const std::string &s) {
    return static_cast<uint64_t>(std::strtoull(s.c_str(), nullptr, 10));
}

/** 将十进制字符串宽松解析为 int64_t（空串/非法串返回 0）。 */
int64_t ParseI64(const std::string &s) {
    return static_cast<int64_t>(std::strtoll(s.c_str(), nullptr, 10));
}

}  // namespace

/**
 * @brief 从 Redis 读取玩家完整会话哈希（HGETALL session:{player_id}）并反序列化为 SessionRecord。
 *
 * 兼容旧版未写 state 或 sessionId 字段的记录：缺省 state 视为 Online，缺省 sessionId 截取 token 前 16 字符。
 * @return Redis 可用且会话存在且 token 非空时返回 true，否则返回 false。
 */
bool SessionStore::LoadSession(uint64_t player_id, SessionRecord *out) {
    if (!out || !available_)
        return false;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return false;
    std::map<std::string, std::string> fields;
    if (!lease->HGetAll(SessionKey(player_id), &fields) || fields.empty())
        return false;
    out->token = fields["token"];
    out->session_id = fields["sessionId"];
    out->device_id = fields["deviceId"];
    out->server_id = static_cast<uint32_t>(std::strtoul(fields["serverId"].c_str(), nullptr, 10));
    out->login_time_sec = ParseI64(fields["loginTime"]);
    out->state = StateFromString(fields["state"]);
    out->gateway_id = fields["gatewayId"];
    out->connection_id = ParseU64(fields["connectionId"]);
    out->generation = ParseU64(fields["generation"]);
    out->disconnect_deadline_sec = ParseI64(fields["disconnectDeadline"]);
    out->gamelogic_instance_id = fields["gamelogicInstanceId"];
    out->map_instance_id = ParseU64(fields["mapInstanceId"]);
    out->map_owner_epoch = ParseU64(fields["mapOwnerEpoch"]);
    out->route_version = ParseU64(fields["routeVersion"]);
    // token 是权威栅栏（fence_token），缺失则视为无效或已损坏会话。
    if (out->token.empty())
        return false;
    if (fields["state"].empty())
        out->state = SessionState::Online;
    if (out->session_id.empty())
        out->session_id = out->token.substr(0, 16);
    return true;
}

/**
 * @brief 无幂等外包装的底层会话创建/顶号实现（由 AcquireSession 持有 operation_id 幂等锁后调用）。
 *
 * 执行流程：
 *   1. 选择健康的 GameLogic 实例（优先读取 HealthyLogicSnapshotStore，否则回落静态配置 logic_instance_ids_；
 *      若请求指定了 preferred_gamelogic_instance_id 且在健康列表中则优先命中，否则按 player_id 取模分配）；
 *   2. 生成高熵随机 fence_token（32B）与 session_id（16B），并将 TTL 钳制到 [default_ttl_sec_, long_ttl_sec_]；
 *   3. 执行 kLuaAcquire Lua 脚本：原子完成新建会话或顶号（kick_other_device=1 时抬升 generation 并带回旧会话快照）；
 *   4. 解析 Lua 返回值并写入 out，最后将玩家加入 Redis 在线集合（TrackOnline）。
 */
bool SessionStore::AcquireSessionUnlocked(const AcquireSessionInput &in,
                                          AcquireSessionResult *out) {
    if (!out)
        return false;
    *out = AcquireSessionResult{};
    if (!available_) {
        out->message = "redis session store unavailable";
        out->error_code = "REDIS_UNAVAILABLE";
        return false;
    }
    if (in.player_id == 0 || in.device_id.empty()) {
        out->message = "player_id and device_id required";
        out->error_code = "INVALID_ARG";
        return false;
    }

    // ---------- 1. 选择目标 GameLogic 实例 ----------
    std::string logic_id;
    {
        auto snap = HealthyLogicSnapshotStore::Instance().Current();
        std::vector<std::string> ids;
        // 只要动态健康快照已初始化（含 kEmpty），就以快照为准，避免把玩家分到已摘除的死节点。
        if (snap && snap->version > 0 &&
            (snap->state == HealthyLogicSnapshot::State::kActive ||
             snap->state == HealthyLogicSnapshot::State::kEmpty ||
             snap->state == HealthyLogicSnapshot::State::kBootstrap)) {
            ids = snap->instance_ids;
        } else {
            std::lock_guard<std::mutex> lk(cfg_mu_);
            ids = logic_instance_ids_;
        }
        if (!in.preferred_gamelogic_instance_id.empty()) {
            bool preferred_ok = false;
            for (const auto &id : ids) {
                if (id == in.preferred_gamelogic_instance_id) {
                    preferred_ok = true;
                    break;
                }
            }
            if (preferred_ok) {
                logic_id = in.preferred_gamelogic_instance_id;
            } else if (!ids.empty()) {
                logic_id = ids[static_cast<size_t>(in.player_id % ids.size())];
            }
        } else if (!ids.empty()) {
            logic_id = ids[static_cast<size_t>(in.player_id % ids.size())];
        }
    }
    if (logic_id.empty()) {
        out->message = "no healthy gamelogic";
        out->error_code = "NO_HEALTHY_GAMELOGIC";
        return false;
    }

    // ---------- 2. 生成会话凭据并规范化 TTL ----------
    const std::string token = GenHex(32);
    const std::string session_id = GenHex(16);
    if (token.empty() || session_id.empty()) {
        out->message = "secure random failed";
        out->error_code = "RNG_FAILED";
        return false;
    }
    const int64_t login_time = NowUnixSec();
    int ttl = static_cast<int>(in.ttl_sec);
    if (ttl <= 0)
        ttl = default_ttl_sec_;
    // 客户端/机器人写过短 TTL（如 300s）会导致压测中途会话键过期；短于默认时抬到 default。
    else if (ttl < default_ttl_sec_)
        ttl = default_ttl_sec_;
    if (ttl > long_ttl_sec_)
        ttl = long_ttl_sec_;

    // ---------- 3. 执行 Redis Lua CAS（新建或顶号） ----------
    auto lease = RedisPool::Instance().Acquire();
    if (!lease) {
        out->message = "redis pool exhausted";
        out->error_code = "POOL_EXHAUSTED";
        return false;
    }

    // KEYS[1]: session:{player_id}
    // ARGV[1..13]: kick_other_device, device_id, token, session_id, server_id, login_time,
    //              gateway_id, logic_id, map_instance_id(0), map_owner_epoch(0), route_version(1),
    //              ttl_sec, now_unix
    std::vector<std::string> keys{SessionKey(in.player_id)};
    std::vector<std::string> args{
        in.kick_other_device ? "1" : "0",
        in.device_id,
        token,
        session_id,
        std::to_string(in.server_id),
        std::to_string(login_time),
        in.gateway_instance_id,
        logic_id,
        "0",
        "0",
        "1",
        std::to_string(ttl),
        std::to_string(NowUnixSec()),
    };
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaAcquire, keys, args, &reply) || reply.size() < 3) {
        out->message = "redis acquire lua failed";
        out->error_code = "LUA_FAILED";
        return false;
    }
    if (reply[0] != "1") {
        out->message = reply.size() > 2 ? reply[2] : "acquire rejected";
        out->error_code = reply.size() > 1 ? reply[1] : "REJECTED";
        return false;
    }

    // ---------- 4. 回填新会话信息与被顶掉的旧会话快照（供 Gateway 踢旧连接或 Bind 失败回滚） ----------
    out->ok = true;
    out->message = "login ok";
    out->generation = ParseU64(reply[2]);
    out->route_version = reply.size() > 3 ? ParseU64(reply[3]) : 1;
    out->kicked_previous = reply.size() > 4 && reply[4] == "1";
    out->fence_token = reply.size() > 5 ? reply[5] : token;
    out->session_id = reply.size() > 6 ? reply[6] : session_id;
    out->gamelogic_instance_id = reply.size() > 7 ? reply[7] : logic_id;
    out->map_instance_id = reply.size() > 8 ? ParseU64(reply[8]) : 0;
    out->map_owner_epoch = reply.size() > 9 ? ParseU64(reply[9]) : 0;
    out->login_time_sec = login_time;
    out->server_id = in.server_id;
    if (out->kicked_previous && reply.size() > 13) {
        out->previous_gateway_instance_id = reply.size() > 10 ? reply[10] : "";
        out->previous_session_id = reply.size() > 11 ? reply[11] : "";
        out->previous_generation = reply.size() > 12 ? ParseU64(reply[12]) : 0;
        out->previous_fence_token = reply.size() > 13 ? reply[13] : "";
        out->previous_device_id = reply.size() > 14 ? reply[14] : "";
        out->previous_gamelogic_instance_id = reply.size() > 15 ? reply[15] : "";
        out->previous_map_instance_id = reply.size() > 16 ? ParseU64(reply[16]) : 0;
        out->previous_map_owner_epoch = reply.size() > 17 ? ParseU64(reply[17]) : 0;
        out->previous_route_version = reply.size() > 18 ? ParseU64(reply[18]) : 0;
        out->previous_server_id =
            reply.size() > 19 ? static_cast<uint32_t>(ParseU64(reply[19])) : 0;
        out->previous_login_time_sec =
            reply.size() > 20 ? static_cast<int64_t>(ParseU64(reply[20])) : 0;
    }
    LOG_INFO << "SessionStore: AcquireSession player_id=" << in.player_id
             << " generation=" << out->generation << " logic=" << out->gamelogic_instance_id
             << " kicked=" << (out->kicked_previous ? 1 : 0)
             << " prev_gw=" << out->previous_gateway_instance_id;
    // 记入 online:players 集合供在线人数统计与巡检。
    TrackOnline(in.player_id);
    return true;
}

/**
 * @brief 正式创建/顶号入口（带 operation_id 幂等保护与耗时监控）。
 *
 * - operation_id 为空时直接调用 AcquireSessionUnlocked；
 * - 非空时通过 BeginOperation 在 Redis 中做幂等占位：
 *   * Done：返回缓存结果；但会复核当前 Redis 会话的 fence_token 是否仍然存在且一致，
 *     若已过期/被登出/被顶号则作废陈旧 DONE 缓存并重新 Acquire；
 *   * Pending：说明并发重试正在执行，短退避（10ms × 最多 50 次）等待结果；
 *   * Execute：执行 AcquireSessionUnlocked，成功写入 CompleteOperation，失败 AbortOperation。
 */
bool SessionStore::AcquireSession(const AcquireSessionInput &in, AcquireSessionResult *out) {
    // RAII 计时器：无论走缓存还是新建路径，统一记录 AcquireSession 耗时分位指标。
    struct AcquireWatch {
        std::chrono::steady_clock::time_point t0{std::chrono::steady_clock::now()};
        ~AcquireWatch() {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
            ServerStats::ObserveSessionAcquireMs(static_cast<uint64_t>(ms < 0 ? 0 : ms));
        }
    } watch;
    if (!out)
        return false;
    *out = AcquireSessionResult{};
    if (in.operation_id.empty())
        return AcquireSessionUnlocked(in, out);

    // 最多轮询 50 次（约 500ms）等待同 operation_id 的在途操作落定。
    for (int attempt = 0; attempt < 50; ++attempt) {
        std::string kind;
        std::string err;
        AcquireSessionResult cached;
        const OpBegin st = BeginOperation(in.operation_id, &cached, &kind, &err);
        if (st == OpBegin::Done) {
            *out = cached;
            if (out->ok && in.player_id != 0) {
                // 防止复用已失效的 DONE 缓存（例如旧连接登出或会话已被其他设备顶掉后同 op 重试）。
                SessionRecord rec;
                if (!LoadSession(in.player_id, &rec) || rec.token.empty() ||
                    (!out->fence_token.empty() && rec.token != out->fence_token)) {
                    LOG_WARN << "SessionStore: stale acquire DONE cache player_id=" << in.player_id
                             << " op=" << in.operation_id
                             << " — session missing or fence mismatch, re-acquire";
                    InvalidateOperation(in.operation_id);
                    continue;
                }
                TrackOnline(in.player_id);
            }
            return out->ok;
        }
        if (st == OpBegin::Error) {
            out->message = err.empty() ? "op begin failed" : err;
            out->error_code = "OP_BEGIN_FAILED";
            return false;
        }
        if (st == OpBegin::Pending) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        // 获得执行权：真正创建会话，并按结果提交或中止幂等记录。
        const bool ok = AcquireSessionUnlocked(in, out);
        if (ok && out->ok)
            CompleteOperation(in.operation_id, "acquire", *out);
        else
            AbortOperation(in.operation_id);
        return ok && out->ok;
    }
    out->message = "operation still pending";
    out->error_code = "OP_IN_PROGRESS";
    return false;
}

/** 兼容旧版单机/直连登录接口：将 game::LoginReq 适配为 AcquireSession 并回填 game::LoginRsp。 */
bool SessionStore::Login(const game::LoginReq &req, game::LoginRsp *rsp) {
    if (!rsp)
        return false;
    rsp->Clear();
    AcquireSessionInput in;
    in.account_id = req.player_id();
    in.player_id = req.player_id();
    in.device_id = req.device_id();
    in.server_id = req.server_id();
    in.ttl_sec = req.ttl_sec();
    in.kick_other_device = req.kick_other_device();
    AcquireSessionResult out;
    if (!AcquireSession(in, &out) || !out.ok) {
        rsp->set_ok(false);
        rsp->set_message(out.message.empty() ? "acquire failed" : out.message);
        return false;
    }
    rsp->set_ok(true);
    rsp->set_message(out.message);
    rsp->set_token(out.fence_token);
    rsp->set_server_id(out.server_id);
    rsp->set_login_time_sec(out.login_time_sec);
    rsp->set_kicked_previous(out.kicked_previous);
    rsp->set_session_id(out.session_id);
    rsp->set_generation(out.generation);
    return true;
}

/**
 * @brief 将当前 Gateway 实例 ID 与 TCP connection_id 绑定到权威会话（fence CAS 校验）。
 *
 * 登录或重连提交完成后调用；绑定成功后刷新在线集并触发好友上线状态扇出回调（friend_presence_fn_）。
 */
bool SessionStore::BindConnection(uint64_t player_id, const std::string &token,
                                  const std::string &gateway_id, uint64_t connection_id) {
    if (!available_ || player_id == 0 || token.empty())
        return false;
    // 用独立作用域及时归还 Redis 连接租约，避免后续 TrackOnline 再次借池时发生连接池耗尽死锁。
    {
        auto lease = RedisPool::Instance().Acquire();
        if (!lease)
            return false;
        std::vector<std::string> keys{SessionKey(player_id)};
        std::vector<std::string> args{token, gateway_id, std::to_string(connection_id),
                                      std::to_string(default_ttl_sec_)};
        std::vector<std::string> reply;
        if (!lease->Eval(kLuaBindConnection, keys, args, &reply) || reply.empty())
            return false;
        if (reply[0] != "1")
            return false;
    }
    TrackOnline(player_id);
    if (friend_presence_fn_)
        friend_presence_fn_(player_id, true);
    return true;
}

/**
 * @brief 将在线会话标记为断线宽限态（DISCONNECTED），与主动 Logout 语义严格区分。
 *
 * 通过 kLuaMarkDisconnected 原子校验 token/generation：
 * - 若玩家已在新连接重连或被顶号（token/generation 不匹配），直接忽略旧连接的迟到断线通知；
 * - 校验通过则置 state=DISCONNECTED、写入 disconnectDeadline 与宽限期 ZSET 索引，
 *   并在地图占位侧标记 parked，等待宽限期内重连或到期扫表清理。
 */
bool SessionStore::MarkDisconnected(uint64_t player_id, const std::string &token,
                                    uint64_t generation) {
    if (!available_ || player_id == 0)
        return false;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return false;
    // 同步传入玩家地图占位键 map:pres:{player_id}，由 Lua 原子联动处理占位态。
    char pres_key[96];
    std::snprintf(pres_key, sizeof(pres_key), "%smap:pres:%llu", key_prefix_.c_str(),
                  static_cast<unsigned long long>(player_id));
    std::vector<std::string> keys{SessionKey(player_id), OnlineSetKey(), GraceIndexKey(), pres_key};
    std::vector<std::string> args{token,
                                  std::to_string(generation),
                                  std::to_string(grace_sec_),
                                  std::to_string(NowUnixSec()),
                                  std::to_string(default_ttl_sec_),
                                  std::to_string(player_id),
                                  key_prefix_};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaMarkDisconnected, keys, args, &reply) || reply.size() < 2)
        return false;
    if (reply[0] != "1") {
        LOG_INFO << "SessionStore: MarkDisconnected ignored player_id=" << player_id
                 << " reason=" << reply[1];
        return false;
    }
    LOG_INFO << "SessionStore: DISCONNECTED player_id=" << player_id << " grace_sec=" << grace_sec_;
    return true;
}

/**
 * @brief 校验玩家会话 token 是否有效且处于 ONLINE 状态。
 *
 * 读取会话后若发现处于 DISCONNECTED 且宽限期已过，会顺带触发 ExpireIfGraceElapsed 惰性清理；
 * 注意返回值 true 表示本次查询 RPC/Redis 成功，令牌是否合法看 rsp->valid()。
 */
bool SessionStore::Validate(const game::ValidateSessionReq &req, game::ValidateSessionRsp *rsp) {
    if (!rsp)
        return false;
    rsp->Clear();
    if (!available_) {
        rsp->set_ok(false);
        rsp->set_message("redis unavailable");
        return false;
    }
    SessionRecord rec;
    bool online = LoadSession(req.player_id(), &rec);
    if (online && ExpireIfGraceElapsed(req.player_id(), &rec))
        online = false;
    rsp->set_online(online && rec.state == SessionState::Online);
    if (!online) {
        rsp->set_ok(true);
        rsp->set_valid(false);
        rsp->set_message("not online");
        return true;
    }
    const bool valid =
        !req.token().empty() && req.token() == rec.token && rec.state == SessionState::Online;
    rsp->set_ok(true);
    rsp->set_valid(valid);
    rsp->set_server_id(rec.server_id);
    rsp->set_device_id(rec.device_id);
    rsp->set_login_time_sec(rec.login_time_sec);
    rsp->set_message(valid ? "token ok" : "token mismatch or not ONLINE");
    return true;
}

/** 查询玩家当前是否处于 ONLINE 状态（DISCONNECTED 宽限期视为 offline）。 */
bool SessionStore::CheckOnline(const game::CheckOnlineReq &req, game::CheckOnlineRsp *rsp) {
    if (!rsp)
        return false;
    rsp->Clear();
    if (!available_) {
        rsp->set_ok(false);
        rsp->set_message("redis unavailable");
        return false;
    }
    const bool online = IsPlayerOnline(req.player_id());
    rsp->set_ok(true);
    rsp->set_online(online);
    rsp->set_message(online ? "online" : "offline");
    return true;
}

/**
 * @brief 主动销毁玩家会话（与 MarkDisconnected 不同：不留宽限期，立即离线）。
 *
 * 流程：
 *   1. 执行 kLuaLogout（校验 fence_token 匹配后删除 session key，已离线则幂等返回 ALREADY_OFFLINE）；
 *   2. 显式释放当前 Redis 连接租约（防止嵌套借池死锁）；
 *   3. 清理地图占位（PlacementStore::ReleaseByPlayer）、移出在线集、清宽限索引，
 *      并触发好友离线状态扇出回调（friend_presence_fn_）。
 */
bool SessionStore::Logout(const game::LogoutReq &req, game::LogoutRsp *rsp) {
    if (!rsp)
        return false;
    rsp->Clear();
    if (!available_) {
        rsp->set_ok(false);
        rsp->set_message("redis unavailable");
        return false;
    }
    auto lease = RedisPool::Instance().Acquire();
    if (!lease) {
        rsp->set_ok(false);
        rsp->set_message("redis pool exhausted");
        return false;
    }
    std::vector<std::string> keys{SessionKey(req.player_id())};
    std::vector<std::string> args{req.token()};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaLogout, keys, args, &reply) || reply.empty()) {
        rsp->set_ok(false);
        rsp->set_message("redis logout lua failed");
        return false;
    }
    if (reply[0] != "1") {
        rsp->set_ok(false);
        rsp->set_message(reply.size() > 2 ? reply[2] : "logout rejected");
        return false;
    }
    rsp->set_ok(true);
    rsp->set_message(reply.size() > 1 && reply[1] == "ALREADY_OFFLINE" ? "already offline"
                                                                       : "logout ok");
    // 提前归还 Redis 连接，避免后续 ReleaseByPlayer / UntrackOnline / ClearGraceIndex 嵌套借池导致饥饿死锁。
    lease = RedisPool::Lease();
    PlacementStore::Instance().ReleaseByPlayer(req.player_id());
    UntrackOnline(req.player_id());
    ClearGraceIndex(req.player_id());
    if (friend_presence_fn_)
        friend_presence_fn_(req.player_id(), false);
    return true;
}

