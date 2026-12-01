/**
 * @file PushReplayStore.cpp
 * @brief 可靠 Push 回放 Redis 实现（Append/Ack/Replay/Snapshot）
 */

#include "PushReplayLuaEmbed.h"
#include "PushReplayStore.h"

#include "Logging.h"
#include "PushReplayCache.h"
#include "RedisPool.h"

#include <cstdlib>
#include <string>
#include <vector>

namespace {

bool UnpackEntry(const std::string &raw, PushReplayEntry *out) {
    if (!out || raw.empty())
        return false;
    const size_t p0 = raw.find('\t');
    if (p0 == std::string::npos)
        return false;
    const size_t p1 = raw.find('\t', p0 + 1);
    if (p1 == std::string::npos)
        return false;
    const uint64_t seq = std::strtoull(raw.substr(0, p0).c_str(), nullptr, 10);
    const size_t type_len =
        static_cast<size_t>(std::strtoul(raw.substr(p0 + 1, p1 - p0 - 1).c_str(), nullptr, 10));
    const size_t type_start = p1 + 1;
    if (type_start + type_len >= raw.size() || raw[type_start + type_len] != '\t')
        return false;
    const std::string type = raw.substr(type_start, type_len);
    const size_t plen_start = type_start + type_len + 1;
    const size_t p2 = raw.find('\t', plen_start);
    if (p2 == std::string::npos)
        return false;
    const size_t payload_len = static_cast<size_t>(
        std::strtoul(raw.substr(plen_start, p2 - plen_start).c_str(), nullptr, 10));
    const size_t payload_start = p2 + 1;
    if (payload_start + payload_len != raw.size())
        return false;
    out->server_seq = seq;
    out->message_type = type;
    out->payload = raw.substr(payload_start, payload_len);
    out->reliable = true;
    return true;
}

}  // namespace

PushReplayStore &PushReplayStore::Instance() {
    static PushReplayStore g;
    return g;
}

bool PushReplayStore::InitFromSessionPrefix(const std::string &key_prefix, size_t cap,
                                            int ttl_sec) {
    if (!key_prefix.empty())
        key_prefix_ = key_prefix;
    if (cap > 0)
        cap_ = cap;
    if (ttl_sec > 0)
        ttl_sec_ = ttl_sec;
    IRedisPool &redis_pool_9 = RedisPool::Instance();
    available_ = redis_pool_9.ready();
    if (available_)
        LOG_INFO << "PushReplayStore ready prefix=" << key_prefix_ << " cap=" << cap_
                 << " ttl_sec=" << ttl_sec_;
    return available_;
}

std::string PushReplayStore::SeqKey(uint64_t player_id, const std::string &session_id) const {
    return key_prefix_ + "push:seq:" + std::to_string(player_id) + ":" + session_id;
}

std::string PushReplayStore::ListKey(uint64_t player_id, const std::string &session_id) const {
    return key_prefix_ + "push:replay:" + std::to_string(player_id) + ":" + session_id;
}

std::string PushReplayStore::MetaKey(uint64_t player_id, const std::string &session_id) const {
    return key_prefix_ + "push:meta:" + std::to_string(player_id) + ":" + session_id;
}

/** INCR seq 并 RPUSH 编码条目；刷新 TTL。失败返回 0。 */
uint64_t PushReplayStore::AppendReliable(uint64_t player_id, const std::string &session_id,
                                         const std::string &message_type,
                                         const std::string &payload) {
    if (!available_ || player_id == 0 || session_id.empty())
        return 0;
    IRedisPool &redis_pool_8 = RedisPool::Instance();
    auto lease = redis_pool_8.Acquire();
    if (!lease)
        return 0;
    std::vector<std::string> keys{SeqKey(player_id, session_id), ListKey(player_id, session_id)};
    std::vector<std::string> args{message_type, payload, std::to_string(cap_),
                                  std::to_string(ttl_sec_)};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaAppend, keys, args, &reply) || reply.empty())
        return 0;
    return std::strtoull(reply[0].c_str(), nullptr, 10);
}

uint64_t PushReplayStore::ReserveSeq(uint64_t player_id, const std::string &session_id) {
    if (!available_ || player_id == 0 || session_id.empty())
        return 0;
    IRedisPool &redis_pool_7 = RedisPool::Instance();
    auto lease = redis_pool_7.Acquire();
    if (!lease)
        return 0;
    std::vector<std::string> keys{SeqKey(player_id, session_id)};
    std::vector<std::string> args{std::to_string(ttl_sec_)};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaReserve, keys, args, &reply) || reply.empty())
        return 0;
    return std::strtoull(reply[0].c_str(), nullptr, 10);
}

bool PushReplayStore::AppendReserved(uint64_t player_id, const std::string &session_id,
                                     uint64_t reserved_seq, const std::string &message_type,
                                     const std::string &payload) {
    if (!available_ || player_id == 0 || session_id.empty() || reserved_seq == 0)
        return false;
    IRedisPool &redis_pool_6 = RedisPool::Instance();
    auto lease = redis_pool_6.Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys{SeqKey(player_id, session_id), ListKey(player_id, session_id)};
    std::vector<std::string> args{std::to_string(reserved_seq), message_type, payload,
                                  std::to_string(cap_), std::to_string(ttl_sec_)};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaAppendReserved, keys, args, &reply) || reply.empty())
        return false;
    return reply[0] == "1";
}

/** 回放 ack 之后条目；缺口则 *need_snapshot。 */
bool PushReplayStore::ReplayAfter(uint64_t player_id, const std::string &session_id,
                                  uint64_t last_acked_seq, std::vector<PushReplayEntry> *out,
                                  bool *need_snapshot) {
    if (!out)
        return false;
    out->clear();
    if (need_snapshot)
        *need_snapshot = false;
    if (!available_ || player_id == 0 || session_id.empty())
        return false;
    IRedisPool &redis_pool_5 = RedisPool::Instance();
    auto lease = redis_pool_5.Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys{ListKey(player_id, session_id), SeqKey(player_id, session_id)};
    std::vector<std::string> args{std::to_string(last_acked_seq)};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaReplay, keys, args, &reply) || reply.size() < 2)
        return false;
    if (reply[0] != "1") {
        if (need_snapshot)
            *need_snapshot = (reply[1] == "NEED_SNAPSHOT");
        return false;
    }
    for (size_t i = 2; i < reply.size(); ++i) {
        PushReplayEntry e;
        if (UnpackEntry(reply[i], &e))
            out->push_back(std::move(e));
    }
    return true;
}

/** CAS 裁剪已确认回放；Gap/Unavailable 不得当成功。 */
PushReplayStore::AckResult PushReplayStore::Ack(uint64_t player_id, const std::string &session_id,
                                                uint64_t ack_seq) {
    AckResult r;
    if (!available_ || player_id == 0 || session_id.empty() || ack_seq == 0) {
        r.status = AckStatus::Invalid;
        r.error_code = "ERR_ACK_INVALID";
        return r;
    }
    IRedisPool &redis_pool_4 = RedisPool::Instance();
    auto lease = redis_pool_4.Acquire();
    if (!lease) {
        r.status = AckStatus::Unavailable;
        r.error_code = "ERR_ACK_UNAVAILABLE";
        return r;
    }
    std::vector<std::string> keys{ListKey(player_id, session_id), MetaKey(player_id, session_id),
                                  SeqKey(player_id, session_id)};
    std::vector<std::string> args{std::to_string(ack_seq), std::to_string(ttl_sec_)};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaAck, keys, args, &reply) || reply.size() < 2) {
        r.status = AckStatus::Unavailable;
        r.error_code = "ERR_ACK_UNAVAILABLE";
        return r;
    }
    if (reply[0] == "1") {
        if (reply[1] == "DUP") {
            r.status = AckStatus::Duplicate;
            r.error_code = "ERR_ACK_DUPLICATE";
        } else {
            r.status = AckStatus::Ok;
            r.error_code.clear();
        }
        r.trimmed_to_seq = ack_seq;
        return r;
    }
    r.error_code = reply[1];
    if (reply[1] == "ERR_ACK_AHEAD")
        r.status = AckStatus::Ahead;
    else if (reply[1] == "ERR_ACK_STALE")
        r.status = AckStatus::Stale;
    else if (reply[1] == "ERR_ACK_GAP" || reply[1] == "NEED_SNAPSHOT")
        r.status = AckStatus::Gap;
    else
        r.status = AckStatus::Invalid;
    return r;
}

bool PushReplayStore::CommitSnapshot(uint64_t player_id, const std::string &session_id,
                                     uint64_t baseline) {
    if (!available_ || player_id == 0 || session_id.empty() || baseline == 0)
        return false;
    IRedisPool &redis_pool_3 = RedisPool::Instance();
    auto lease = redis_pool_3.Acquire();
    if (!lease)
        return false;
    std::vector<std::string> keys{ListKey(player_id, session_id), MetaKey(player_id, session_id),
                                  SeqKey(player_id, session_id)};
    std::vector<std::string> args{std::to_string(baseline), std::to_string(ttl_sec_)};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaCommitSnapshot, keys, args, &reply) || reply.empty())
        return false;
    return reply[0] == "1";
}

uint64_t PushReplayStore::CurrentSeq(uint64_t player_id, const std::string &session_id) {
    if (!available_ || player_id == 0 || session_id.empty())
        return 0;
    IRedisPool &redis_pool_2 = RedisPool::Instance();
    auto lease = redis_pool_2.Acquire();
    if (!lease)
        return 0;
    std::vector<std::string> keys{SeqKey(player_id, session_id)};
    std::vector<std::string> args;
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaGetSeq, keys, args, &reply) || reply.empty())
        return 0;
    return std::strtoull(reply[0].c_str(), nullptr, 10);
}

bool PushReplayStore::InvalidateSession(uint64_t player_id, const std::string &session_id) {
    if (!available_ || player_id == 0 || session_id.empty())
        return false;
    IRedisPool &redis_pool_1 = RedisPool::Instance();
    auto lease = redis_pool_1.Acquire();
    if (!lease)
        return false;
    const char *lua = kPushInvalidateSessionLua;
    std::vector<std::string> keys{SeqKey(player_id, session_id), ListKey(player_id, session_id),
                                  MetaKey(player_id, session_id)};
    std::vector<std::string> args;
    std::vector<std::string> reply;
    return lease->Eval(lua, keys, args, &reply);
}
