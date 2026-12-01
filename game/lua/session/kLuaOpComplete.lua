
local key = KEYS[1]
local payload = ARGV[1]
local ttl = tonumber(ARGV[2]) or 86400
redis.call('SET', key, payload, 'EX', ttl)
return {'1'}
