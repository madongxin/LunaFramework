/**
 * @file PushReplayStore.cpp
 * @brief 可靠 Push 回放 Redis 实现（Append/Ack/Replay/Snapshot）
 */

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

const char kLuaAppend[] = R"LUA(
local seq_key = KEYS[1]
local list_key = KEYS[2]
local typ = ARGV[1]
local payload = ARGV[2]
local cap = tonumber(ARGV[3])
local ttl = tonumber(ARGV[4])
local seq = redis.call('INCR', seq_key)
local entry = tostring(seq) .. '\t' .. tostring(string.len(typ)) .. '\t' .. typ .. '\t' .. tostring(string.len(payload)) .. '\t' .. payload
redis.call('RPUSH', list_key, entry)
redis.call('LTRIM', list_key, -cap, -1)
redis.call('EXPIRE', list_key, ttl)
redis.call('EXPIRE', seq_key, ttl)
return {tostring(seq)}
)LUA";

const char kLuaReserve[] = R"LUA(
local seq_key = KEYS[1]
local ttl = tonumber(ARGV[1])
local seq = redis.call('INCR', seq_key)
if ttl and ttl > 0 then redis.call('EXPIRE', seq_key, ttl) end
return {tostring(seq)}
)LUA";

const char kLuaAppendReserved[] = R"LUA(
local seq_key = KEYS[1]
local list_key = KEYS[2]
local want = tonumber(ARGV[1])
local typ = ARGV[2]
local payload = ARGV[3]
local cap = tonumber(ARGV[4])
local ttl = tonumber(ARGV[5])
local cur = tonumber(redis.call('GET', seq_key) or '0') or 0
if cur ~= want then
  return {'0', 'SEQ_MISMATCH'}
end
-- 同 reserved seq 幂等：已存在则不重复 RPUSH
local n = redis.call('LLEN', list_key)
if n > 0 then
  local last_entry = redis.call('LINDEX', list_key, -1)
  local last_seq = tonumber(string.match(last_entry or '', '^(%d+)')) or 0
  if last_seq == want then
    redis.call('EXPIRE', list_key, ttl)
    redis.call('EXPIRE', seq_key, ttl)
    return {'1', 'OK'}
  end
end
local entry = tostring(want) .. '\t' .. tostring(string.len(typ)) .. '\t' .. typ .. '\t' .. tostring(string.len(payload)) .. '\t' .. payload
redis.call('RPUSH', list_key, entry)
redis.call('LTRIM', list_key, -cap, -1)
redis.call('EXPIRE', list_key, ttl)
redis.call('EXPIRE', seq_key, ttl)
return {'1', 'OK'}
)LUA";

const char kLuaReplay[] = R"LUA(
local list_key = KEYS[1]
local seq_key = KEYS[2]
local last = tonumber(ARGV[1]) or 0
local cur = tonumber(redis.call('GET', seq_key) or '0') or 0
local entries = redis.call('LRANGE', list_key, 0, -1)
local expected = last + 1
local out = {'1', 'OK'}
for _, v in ipairs(entries) do
  local seq = tonumber(string.match(v, '^(%d+)'))
  if seq then
    if seq <= last then
      -- skip already acked
    elseif seq == expected then
      out[#out + 1] = v
      expected = expected + 1
    elseif seq > expected then
      return {'0', 'NEED_SNAPSHOT'}
    end
  end
end
-- 尾部已 Reserve 但未写入 / 空洞：cur 仍领先 expected
if cur >= expected then
  return {'0', 'NEED_SNAPSHOT'}
end
return out
)LUA";

const char kLuaAck[] = R"LUA(
local list_key = KEYS[1]
local meta_key = KEYS[2]
local seq_key = KEYS[3]
local ack = tonumber(ARGV[1])
local ttl = tonumber(ARGV[2])
if not ack or ack <= 0 then
  return {'0', 'ERR_ACK_INVALID'}
end
local cur = tonumber(redis.call('GET', seq_key) or '0') or 0
local last = tonumber(redis.call('HGET', meta_key, 'lastAck') or '0') or 0
if ack > cur then
  return {'0', 'ERR_ACK_AHEAD', tostring(cur), tostring(last)}
end
if ack < last then
  return {'0', 'ERR_ACK_STALE', tostring(cur), tostring(last)}
end
if ack == last then
  redis.call('EXPIRE', meta_key, ttl)
  return {'1', 'DUP', tostring(ack)}
end
-- 已被 cap 截掉的前缀不构成空洞。列表里还能看到的区间若缺号，仍要快照。
-- 最近一次成功快照的 baseline 及以前，客户端已经用全量状态对齐，直接接受。
local present = {}
local oldest = nil
local entries = redis.call('LRANGE', list_key, 0, -1)
for _, v in ipairs(entries) do
  local seq = tonumber(string.match(v, '^(%d+)'))
  if seq then
    if not oldest or seq < oldest then oldest = seq end
    if seq > last and seq <= ack then
      present[seq] = true
    end
  end
end
local snap = tonumber(redis.call('HGET', meta_key, 'snapBaseline') or '0') or 0
if ack > snap then
  local start = last + 1
  if oldest and oldest > start then start = oldest end
  for s = start, ack do
    if not present[s] then
      return {'0', 'NEED_SNAPSHOT', tostring(cur), tostring(last)}
    end
  end
end
while true do
  local v = redis.call('LINDEX', list_key, 0)
  if not v then break end
  local seq = tonumber(string.match(v, '^(%d+)'))
  if not seq or seq > ack then break end
  redis.call('LPOP', list_key)
end
redis.call('HSET', meta_key, 'lastAck', tostring(ack))
redis.call('EXPIRE', meta_key, ttl)
redis.call('EXPIRE', list_key, ttl)
redis.call('EXPIRE', seq_key, ttl)
return {'1', 'OK', tostring(ack)}
)LUA";

const char kLuaCommitSnapshot[] = R"LUA(
local list_key = KEYS[1]
local meta_key = KEYS[2]
local seq_key = KEYS[3]
local baseline = tonumber(ARGV[1]) or 0
local ttl = tonumber(ARGV[2])
local cur = tonumber(redis.call('GET', seq_key) or '0') or 0
local last = tonumber(redis.call('HGET', meta_key, 'lastAck') or '0') or 0
local snap = tonumber(redis.call('HGET', meta_key, 'snapBaseline') or '0') or 0
if baseline > cur then baseline = cur end
if baseline < 0 then baseline = 0 end
local ack = last
if baseline > ack then ack = baseline end
if baseline > snap then snap = baseline end
redis.call('HSET', meta_key, 'lastAck', tostring(ack))
redis.call('HSET', meta_key, 'snapBaseline', tostring(snap))
while true do
  local v = redis.call('LINDEX', list_key, 0)
  if not v then break end
  local seq = tonumber(string.match(v, '^(%d+)'))
  if not seq or seq > ack then break end
  redis.call('LPOP', list_key)
end
redis.call('EXPIRE', meta_key, ttl)
redis.call('EXPIRE', list_key, ttl)
redis.call('EXPIRE', seq_key, ttl)
return {'1', tostring(ack), tostring(snap)}
)LUA";

const char kLuaGetSeq[] = R"LUA(
local v = redis.call('GET', KEYS[1])
if not v then return {'0'} end
return {tostring(v)}
)LUA";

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
    available_ = RedisPool::Instance().ready();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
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
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return false;
    const char *lua = R"LUA(
redis.call('DEL', KEYS[1], KEYS[2], KEYS[3])
return {'1'}
)LUA";
    std::vector<std::string> keys{SeqKey(player_id, session_id), ListKey(player_id, session_id),
                                  MetaKey(player_id, session_id)};
    std::vector<std::string> args;
    std::vector<std::string> reply;
    return lease->Eval(lua, keys, args, &reply);
}
