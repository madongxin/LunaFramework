/**
 * @file SessionStoreLifecycle.cpp
 * @brief 会话生命周期：创建、登录、绑定、断线宽限、校验、在线查询、主动下线。
 * 从 SessionStore.cpp 原样搬迁，不改函数体。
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

int64_t NowUnixSec() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

std::string GenHex(size_t n) {
    std::string s;
    if (!SecureRandom::Hex(n, &s))
        return {};
    return s;
}

using namespace session_store_lua;

uint64_t ParseU64(const std::string &s) {
    return static_cast<uint64_t>(std::strtoull(s.c_str(), nullptr, 10));
}

int64_t ParseI64(const std::string &s) {
    return static_cast<int64_t>(std::strtoll(s.c_str(), nullptr, 10));
}

}  // namespace

bool SessionStore::LoadSession(uint64_t player_id, SessionRecord *out) {
    if (!out || !available_)
        return false;
    IRedisPool &redis_pool_5 = RedisPool::Instance();
    auto lease = redis_pool_5.Acquire();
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
    if (out->token.empty())
        return false;
    if (fields["state"].empty())
        out->state = SessionState::Online;
    if (out->session_id.empty())
        out->session_id = out->token.substr(0, 16);
    return true;
}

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

    std::string logic_id;
    {
        auto snap = HealthyLogicSnapshotStore::Instance().Current();
        std::vector<std::string> ids;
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

    IRedisPool &redis_pool_4 = RedisPool::Instance();
    auto lease = redis_pool_4.Acquire();
    if (!lease) {
        out->message = "redis pool exhausted";
        out->error_code = "POOL_EXHAUSTED";
        return false;
    }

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
    TrackOnline(in.player_id);
    return true;
}

/** 正式创建/顶号；operation_id 幂等；分配 fence+Logic。 */
bool SessionStore::AcquireSession(const AcquireSessionInput &in, AcquireSessionResult *out) {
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

    for (int attempt = 0; attempt < 50; ++attempt) {
        std::string kind;
        std::string err;
        AcquireSessionResult cached;
        const OpBegin st = BeginOperation(in.operation_id, &cached, &kind, &err);
        if (st == OpBegin::Done) {
            *out = cached;
            if (out->ok && in.player_id != 0) {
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

bool SessionStore::BindConnection(uint64_t player_id, const std::string &token,
                                  const std::string &gateway_id, uint64_t connection_id) {
    if (!available_ || player_id == 0 || token.empty())
        return false;
    {
        IRedisPool &redis_pool_3 = RedisPool::Instance();
        auto lease = redis_pool_3.Acquire();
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

/** 断线宽限；≠ Logout。gen/token 不匹配则忽略旧连接。 */
bool SessionStore::MarkDisconnected(uint64_t player_id, const std::string &token,
                                    uint64_t generation) {
    if (!available_ || player_id == 0)
        return false;
    IRedisPool &redis_pool_2 = RedisPool::Instance();
    auto lease = redis_pool_2.Acquire();
    if (!lease)
        return false;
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

/** 主动销会话；与 MarkDisconnected 语义不同。 */
bool SessionStore::Logout(const game::LogoutReq &req, game::LogoutRsp *rsp) {
    if (!rsp)
        return false;
    rsp->Clear();
    if (!available_) {
        rsp->set_ok(false);
        rsp->set_message("redis unavailable");
        return false;
    }
    IRedisPool &redis_pool_1 = RedisPool::Instance();
    auto lease = redis_pool_1.Acquire();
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
    lease = RedisPool::Lease();
    IPlacementStore &placement_1 = PlacementStore::Instance();
    placement_1.ReleaseByPlayer(req.player_id());
    UntrackOnline(req.player_id());
    ClearGraceIndex(req.player_id());
    if (friend_presence_fn_)
        friend_presence_fn_(req.player_id(), false);
    return true;
}

