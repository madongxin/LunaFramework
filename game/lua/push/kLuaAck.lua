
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
