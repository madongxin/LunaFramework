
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
