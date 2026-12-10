/**
 * @file SessionStoreReconnect.cpp
 * @brief SessionStore 断线重连实现：一步重连（Reconnect / ReconnectSession）与两阶段重连事务（Prepare / Commit / Abort）。
 *
 * 两阶段重连设计（正式 Gateway 路径使用）：
 * - PrepareReconnect：校验宽限期内 session_id + reconnect_ticket，写入带短 TTL 的候选键
 *   `reconnect:pending:{operation_id}` 并返回 candidate_fence / candidate_generation，不立即改写正式会话；
 * - CommitReconnect：待 GameLogic.BindPlayer 成功后，原子将候选凭据提升为正式 fence/generation 与新 Gateway 归属；
 * - AbortReconnect：BindPlayer 失败或缺少 Logic 路由时，清理候选键，会话仍保留在宽限期内供重试。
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

/** 返回当前 Unix 秒级时间戳。 */
int64_t NowUnixSec() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

/** 生成长度为 n 字节的加密安全随机十六进制串（用于轮换 fence_token）。 */
std::string GenHex(size_t n) {
    std::string s;
    if (!SecureRandom::Hex(n, &s))
        return {};
    return s;
}

using namespace session_store_lua;

/** 将十进制字符串宽松解析为 uint64_t。 */
uint64_t ParseU64(const std::string &s) {
    return static_cast<uint64_t>(std::strtoull(s.c_str(), nullptr, 10));
}

}  // namespace

/** 兼容旧版一步重连接口（不返回路由快照）。 */
bool SessionStore::Reconnect(const game::ReconnectReq &req, game::ReconnectRsp *rsp) {
    return Reconnect(req, rsp, nullptr);
}

/** 兼容旧版一步重连接口：将 game::ReconnectReq 适配为 ReconnectSession，并可选输出路由快照。 */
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

/**
 * @brief 一步重连（带可选 operation_id 幂等保护）。
 *
 * - 通过 kLuaReconnect 原子校验 DISCONNECTED 宽限期未超时且 session_id/ticket 匹配，
 *   成功后轮换 fence_token、恢复 state=ONLINE 并重新加入 online:players；
 * - 若携带 operation_id，则通过 BeginOperation / CompleteOperation / AbortOperation 防止超时重试重复轮换。
 */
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

    // 实际执行一次 Redis Lua 重连 CAS，并回填 out / route_out 及在线集合。
    auto run_once = [&]() -> bool {
        const std::string new_token = GenHex(32);
        if (new_token.empty()) {
            out->message = "secure random failed";
            out->error_code = "RNG_FAILED";
            return false;
        }
        auto lease = RedisPool::Instance().Acquire();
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

    // 带 operation_id 的幂等轮询：最多等待 50×10ms 让同 op 的并发请求完成。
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

/**
 * @brief 两阶段重连第一阶段（Prepare）：校验宽限期与 ticket，创建带 TTL 的候选重连凭据。
 *
 * 成功后在 out 中返回 candidate fence_token、candidate generation 及原 Logic/Map 路由，
 * 供 Gateway 先去目标 GameLogic 执行 BindPlayer；此时正式会话尚未切换为 ONLINE。
 */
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
    auto lease = RedisPool::Instance().Acquire();
    if (!lease) {
        out->message = "redis pool exhausted";
        out->error_code = "POOL_EXHAUSTED";
        return false;
    }
    // KEYS[1]: session:{player_id}, KEYS[2]: reconnect:pending:{operation_id}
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

/**
 * @brief 两阶段重连第二阶段（Commit）：原子校验候选键后提交新 fence/generation 与新 Gateway 归属。
 *
 * kLuaCommitReconnect 成功后会话恢复为 ONLINE 并删除 reconnect:pending 键；
 * 若原本绑定了旧 Gateway，reply[9..12] 会带回旧连接信息供上层审计或清理。
 */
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
    auto lease = RedisPool::Instance().Acquire();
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

/**
 * @brief 两阶段重连中止（Abort）：校验 candidate_fence 匹配后删除 reconnect:pending:{operation_id}。
 *
 * 仅清理候选态，不破坏玩家原本处于宽限期的会话记录。
 */
bool SessionStore::AbortReconnect(uint64_t player_id, const std::string &operation_id,
                                  const std::string &candidate_fence) {
    (void)player_id;
    if (!available_ || operation_id.empty())
        return false;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys{ReconnectPendingKey(operation_id)};
    std::vector<std::string> args{operation_id, candidate_fence};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaAbortReconnect, keys, args, &reply) || reply.empty())
        return false;
    return reply[0] == "1";
}

