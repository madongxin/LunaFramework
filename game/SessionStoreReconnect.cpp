/**
 * @file SessionStoreReconnect.cpp
 * @brief 重连事务：宽限内重连，以及 Prepare / Commit / Abort。
 * 从 SessionStore.cpp 原样搬迁，不改函数体。
 */

#include "SessionStoreReconnect.h"

#include "SessionStore.h"
#include "SessionStoreLua.h"
#include "game.pb.h"

#include "Logging.h"
#include "RedisPool.h"
#include "SecureRandom.h"
#include "ServerStats.h"

#include <chrono>
#include <cstdlib>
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

}  // namespace

bool SessionStore::Reconnect(const game::ReconnectReq &req, game::ReconnectRsp *rsp) {
    return Reconnect(req, rsp, nullptr);
}

bool SessionStore::Reconnect(const game::ReconnectReq &req, game::ReconnectRsp *rsp,
                             SessionRecord *route_out) {
    ReconnectSessionInput in;
    in.player_id = req.player_id();
    in.session_id = req.session_id();
    in.reconnect_ticket = req.reconnect_ticket();
    in.last_server_seq = req.last_server_seq();
    AcquireSessionResult out;
    SessionRecord route;
    const bool ok = ReconnectSession(in, &out, route_out ? &route : nullptr);
    if (!rsp)
        return ok;
    rsp->Clear();
    rsp->set_ok(ok && out.ok);
    rsp->set_message(out.message);
    rsp->set_token(out.fence_token);
    rsp->set_session_id(out.session_id);
    rsp->set_generation(out.generation);
    if (route_out && ok && out.ok)
        *route_out = route;
    return ok && out.ok;
}

bool SessionStore::ReconnectSession(const ReconnectSessionInput &in, AcquireSessionResult *out,
                                    SessionRecord *route_out) {
    if (!out)
        return false;
    *out = AcquireSessionResult{};
    if (route_out)
        *route_out = SessionRecord{};
    if (!available_) {
        out->message = "redis unavailable";
        out->error_code = "REDIS_UNAVAILABLE";
        return false;
    }
    if (in.player_id == 0 || in.session_id.empty() || in.reconnect_ticket.empty()) {
        out->message = "player_id/session_id/reconnect_ticket required";
        out->error_code = "INVALID_ARG";
        return false;
    }

    auto run_once = [&]() -> bool {
        const std::string new_token = GenHex(32);
        if (new_token.empty()) {
            out->message = "secure random failed";
            out->error_code = "RNG_FAILED";
            return false;
        }
        IRedisPool &redis_pool_4 = RedisPool::Instance();
        auto lease = redis_pool_4.Acquire();
        if (!lease) {
            out->message = "redis pool exhausted";
            out->error_code = "POOL_EXHAUSTED";
            return false;
        }
        std::vector<std::string> keys{SessionKey(in.player_id)};
        std::vector<std::string> args{in.session_id, in.reconnect_ticket, new_token,
                                      std::to_string(default_ttl_sec_),
                                      std::to_string(NowUnixSec())};
        std::vector<std::string> reply;
        if (!lease->Eval(kLuaReconnect, keys, args, &reply) || reply.size() < 3) {
            out->message = "redis reconnect lua failed";
            out->error_code = "LUA_FAILED";
            return false;
        }
        if (reply[0] != "1") {
            out->message = reply.size() > 2 ? reply[2] : "reconnect rejected";
            out->error_code = reply.size() > 1 ? reply[1] : "REJECTED";
            return false;
        }
        out->ok = true;
        out->message = "reconnect ok";
        out->fence_token = reply.size() > 2 ? reply[2] : new_token;
        out->session_id = reply.size() > 3 ? reply[3] : in.session_id;
        out->generation = reply.size() > 4 ? ParseU64(reply[4]) : 0;
        out->gamelogic_instance_id = reply.size() > 5 ? reply[5] : "";
        out->map_instance_id = reply.size() > 6 ? ParseU64(reply[6]) : 0;
        out->map_owner_epoch = reply.size() > 7 ? ParseU64(reply[7]) : 0;
        out->route_version = reply.size() > 8 ? ParseU64(reply[8]) : 0;
        if (route_out) {
            route_out->token = out->fence_token;
            route_out->session_id = out->session_id;
            route_out->generation = out->generation;
            route_out->state = SessionState::Online;
            route_out->gamelogic_instance_id = out->gamelogic_instance_id;
            route_out->map_instance_id = out->map_instance_id;
            route_out->map_owner_epoch = out->map_owner_epoch;
            route_out->route_version = out->route_version;
        }
        LOG_INFO << "SessionStore: Reconnect player_id=" << in.player_id
                 << " generation=" << out->generation << " logic=" << out->gamelogic_instance_id;
        TrackOnline(in.player_id);
        return true;
    };

    if (in.operation_id.empty())
        return run_once() && out->ok;

    for (int attempt = 0; attempt < 50; ++attempt) {
        std::string kind;
        std::string err;
        AcquireSessionResult cached;
        const OpBegin st = BeginOperation(in.operation_id, &cached, &kind, &err);
        if (st == OpBegin::Done) {
            *out = cached;
            if (route_out && out->ok) {
                route_out->token = out->fence_token;
                route_out->session_id = out->session_id;
                route_out->generation = out->generation;
                route_out->state = SessionState::Online;
                route_out->gamelogic_instance_id = out->gamelogic_instance_id;
                route_out->map_instance_id = out->map_instance_id;
                route_out->map_owner_epoch = out->map_owner_epoch;
                route_out->route_version = out->route_version;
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
        const bool ok = run_once();
        if (ok && out->ok)
            CompleteOperation(in.operation_id, "reconnect", *out);
        else
            AbortOperation(in.operation_id);
        return ok && out->ok;
    }
    out->message = "operation still pending";
    out->error_code = "OP_IN_PROGRESS";
    return false;
}

bool SessionStore::PrepareReconnect(const ReconnectSessionInput &in, AcquireSessionResult *out) {
    if (!out)
        return false;
    *out = AcquireSessionResult{};
    if (!available_) {
        out->message = "redis unavailable";
        out->error_code = "REDIS_UNAVAILABLE";
        return false;
    }
    if (in.player_id == 0 || in.session_id.empty() || in.reconnect_ticket.empty() ||
        in.operation_id.empty()) {
        out->message = "player_id/session_id/ticket/operation_id required";
        out->error_code = "INVALID_ARG";
        return false;
    }
    const std::string cand = GenHex(32);
    if (cand.empty()) {
        out->message = "secure random failed";
        out->error_code = "RNG_FAILED";
        return false;
    }
    IRedisPool &redis_pool_3 = RedisPool::Instance();
    auto lease = redis_pool_3.Acquire();
    if (!lease) {
        out->message = "redis pool exhausted";
        out->error_code = "POOL_EXHAUSTED";
        return false;
    }
    std::vector<std::string> keys{SessionKey(in.player_id), ReconnectPendingKey(in.operation_id)};
    std::vector<std::string> args{in.session_id,
                                  in.reconnect_ticket,
                                  cand,
                                  std::to_string(kReconnectPrepareTtlSec),
                                  std::to_string(NowUnixSec()),
                                  in.operation_id};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaPrepareReconnect, keys, args, &reply) || reply.size() < 3) {
        ServerStats::redis_lua_errors.fetch_add(1, std::memory_order_relaxed);
        out->message = "redis prepare lua failed";
        out->error_code = "LUA_FAILED";
        return false;
    }
    if (reply[0] != "1") {
        out->message = reply.size() > 2 ? reply[2] : "prepare rejected";
        out->error_code = reply.size() > 1 ? reply[1] : "REJECTED";
        return false;
    }
    out->ok = true;
    out->message = "prepare ok";
    out->fence_token = reply.size() > 2 ? reply[2] : cand;
    out->generation = reply.size() > 3 ? ParseU64(reply[3]) : 0;
    out->session_id = reply.size() > 4 ? reply[4] : in.session_id;
    out->gamelogic_instance_id = reply.size() > 5 ? reply[5] : "";
    out->map_instance_id = reply.size() > 6 ? ParseU64(reply[6]) : 0;
    out->map_owner_epoch = reply.size() > 7 ? ParseU64(reply[7]) : 0;
    out->route_version = reply.size() > 8 ? ParseU64(reply[8]) : 0;
    return true;
}

bool SessionStore::CommitReconnect(uint64_t player_id, const std::string &operation_id,
                                   const std::string &candidate_fence,
                                   uint64_t candidate_generation,
                                   const std::string &gateway_instance_id, uint64_t connection_id,
                                   AcquireSessionResult *out) {
    if (!out)
        return false;
    *out = AcquireSessionResult{};
    if (!available_) {
        out->message = "redis unavailable";
        out->error_code = "REDIS_UNAVAILABLE";
        return false;
    }
    if (player_id == 0 || operation_id.empty() || candidate_fence.empty()) {
        out->message = "commit args required";
        out->error_code = "INVALID_ARG";
        return false;
    }
    IRedisPool &redis_pool_2 = RedisPool::Instance();
    auto lease = redis_pool_2.Acquire();
    if (!lease) {
        out->message = "redis pool exhausted";
        out->error_code = "POOL_EXHAUSTED";
        return false;
    }
    SessionRecord rec;
    const std::string sid = LoadSession(player_id, &rec) ? rec.session_id : std::string();
    std::vector<std::string> keys{SessionKey(player_id), ReconnectPendingKey(operation_id)};
    std::vector<std::string> args{sid,
                                  operation_id,
                                  candidate_fence,
                                  std::to_string(candidate_generation),
                                  std::to_string(default_ttl_sec_),
                                  gateway_instance_id,
                                  std::to_string(connection_id)};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaCommitReconnect, keys, args, &reply) || reply.size() < 3) {
        out->message = "redis commit lua failed";
        out->error_code = "LUA_FAILED";
        return false;
    }
    if (reply[0] != "1") {
        out->message = reply.size() > 2 ? reply[2] : "commit rejected";
        out->error_code = reply.size() > 1 ? reply[1] : "REJECTED";
        return false;
    }
    out->ok = true;
    out->message = "commit ok";
    out->fence_token = reply.size() > 2 ? reply[2] : candidate_fence;
    out->session_id = reply.size() > 3 ? reply[3] : sid;
    out->generation = reply.size() > 4 ? ParseU64(reply[4]) : candidate_generation;
    out->gamelogic_instance_id = reply.size() > 5 ? reply[5] : "";
    out->map_instance_id = reply.size() > 6 ? ParseU64(reply[6]) : 0;
    out->map_owner_epoch = reply.size() > 7 ? ParseU64(reply[7]) : 0;
    out->route_version = reply.size() > 8 ? ParseU64(reply[8]) : 0;
    if (reply.size() > 12) {
        out->previous_gateway_instance_id = reply[9];
        out->previous_generation = ParseU64(reply[10]);
        out->previous_session_id = reply[11];
        out->previous_connection_id = ParseU64(reply[12]);
    }
    return true;
}

bool SessionStore::AbortReconnect(uint64_t player_id, const std::string &operation_id,
                                  const std::string &candidate_fence) {
    (void)player_id;
    if (!available_ || operation_id.empty())
        return false;
    IRedisPool &redis_pool_1 = RedisPool::Instance();
    auto lease = redis_pool_1.Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys{ReconnectPendingKey(operation_id)};
    std::vector<std::string> args{operation_id, candidate_fence};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaAbortReconnect, keys, args, &reply) || reply.empty())
        return false;
    return reply[0] == "1";
}

