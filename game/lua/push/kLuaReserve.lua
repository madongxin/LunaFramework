
local seq_key = KEYS[1]
local ttl = tonumber(ARGV[1])
local seq = redis.call('INCR', seq_key)
if ttl and ttl > 0 then redis.call('EXPIRE', seq_key, ttl) end
return {tostring(seq)}
