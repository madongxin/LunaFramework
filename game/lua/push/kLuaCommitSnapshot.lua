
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
