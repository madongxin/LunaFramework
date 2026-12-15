/** 会话操作记录。只管理 operation_id 占位、结果缓存及失效，重连事务仍由 SessionStoreReconnect.cpp 处理。 */
#include "SessionFnLuaEmbed.h"
#include "SessionStore.h"
#include "RedisClient.h"
#include "RedisPool.h"
#include "ServerStats.h"
#include "SessionStoreLua.h"

#include <atomic>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace session_store_lua;

/** 幂等操作结果键：{prefix}sessop:{operation_id}（存 PENDING 或 DONE|...）。 */
std::string SessionStore::OpKey(const std::string &operation_id) const {
    return key_prefix_ + "sessop:" + operation_id;
}

/** 两阶段重连候选键：{prefix}reconnect:pending:{operation_id}（带短 TTL）。 */
std::string SessionStore::ReconnectPendingKey(const std::string &operation_id) const {
    return key_prefix_ + "reconnect:pending:" + operation_id;
}

namespace {

/** 将字符串中的分隔符 '|' 替换为空格，防止破坏 PackOpResult 的管道分隔格式。 */
std::string SanitizeOpField(std::string s) {
    for (char &c : s) {
        if (c == '|')
            c = ' ';
    }
    return s;
}

/** 将幂等结果序列化为 "DONE|kind|ok|...|previous_*" 扁平字符串，供 Redis 字符串值持久化。 */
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

/** 反序列化 PackOpResult 生成的字符串；兼容旧版 14 字段与新版带 previous_* 的 25 字段格式。 */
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

/** 从 Redis 读取 sessop:{operation_id} 的当前状态（NotFound / Pending / Done）及缓存结果。 */
bool SessionStore::LoadOperationResult(const std::string &operation_id, SessionOpStatus *status,
                                       std::string *op_kind, AcquireSessionResult *out) {
    if (!available_ || operation_id.empty() || !status)
        return false;
    auto lease = RedisPool::Instance().Acquire();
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

/**
 * @brief 尝试对 operation_id 抢占幂等执行权（kLuaOpBegin，占位 TTL=120s）。
 *
 * 返回值含义：
 * - Execute：首次执行，调用方应继续实际业务并在结束时调 CompleteOperation / AbortOperation；
 * - Done：已有成功结果，直接从 cached 返回；
 * - Pending：其他并发请求正在执行，调用方可短退避重试；
 * - Error：Redis 不可用或缓存载荷损坏。
 */
SessionStore::OpBegin SessionStore::BeginOperation(const std::string &operation_id,
                                                   AcquireSessionResult *cached,
                                                   std::string *op_kind_out, std::string *err) {
    if (operation_id.empty())
        return OpBegin::Execute;
    auto lease = RedisPool::Instance().Acquire();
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

/** 将成功的幂等结果写入 sessop:{operation_id}（TTL=86400s）；若 result.ok 为 false 则转走 AbortOperation。 */
bool SessionStore::CompleteOperation(const std::string &operation_id, const std::string &op_kind,
                                     const AcquireSessionResult &result) {
    if (operation_id.empty() || !result.ok)
        return AbortOperation(operation_id);
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys{OpKey(operation_id)};
    std::vector<std::string> args{PackOpResult(op_kind, result), "86400"};
    std::vector<std::string> reply;
    return lease->Eval(kLuaOpComplete, keys, args, &reply) && !reply.empty() && reply[0] == "1";
}

/** 清理未成功的 PENDING 幂等占位键，允许调用方重试同一 operation_id。 */
bool SessionStore::AbortOperation(const std::string &operation_id) {
    if (operation_id.empty())
        return true;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys{OpKey(operation_id)};
    std::vector<std::string> args;
    std::vector<std::string> reply;
    return lease->Eval(kLuaOpAbort, keys, args, &reply);
}

/**
 * @brief 查询指定 operation_id 的幂等执行状态（供 RPC 超时后的结果对账）。
 *
 * 先查 sessop:{op}；若未找到再兜底检查 reconnect:pending:{op} 是否仍在 TTL 内，
 * 若存在说明两阶段重连尚处于 Prepare 未 Commit 状态，返回 Pending。
 */
bool SessionStore::GetSessionOperation(const std::string &operation_id, SessionOpStatus *status,
                                       std::string *op_kind, AcquireSessionResult *out) {
    if (!LoadOperationResult(operation_id, status, op_kind, out))
        return false;
    if (!status || *status != SessionOpStatus::NotFound)
        return true;
    // 重连候选键带 TTL。键还在说明 Prepare 未过期，结果尚未 Commit，返回 Pending。
    // 键被 EXPIRE 删掉之后返回 NotFound，调用方按 Abort 处理。
    auto lease = RedisPool::Instance().Acquire();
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

/** 强制删除已缓存的 sessop:{operation_id}（用于 Bind 失败回滚或检测到陈旧 DONE 缓存时允许重跑）。 */
bool SessionStore::InvalidateOperation(const std::string &operation_id) {
    if (!available_ || operation_id.empty())
        return false;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys{OpKey(operation_id)};
    std::vector<std::string> args;
    std::vector<std::string> reply;
    return lease->Eval(kLuaOpInvalidate, keys, args, &reply) && !reply.empty() && reply[0] == "1";
}
