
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
