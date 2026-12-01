
local pres_key = KEYS[1]
local prefix = ARGV[1]
local player = ARGV[2]
local raw = redis.call('HGETALL', pres_key)
if #raw == 0 then return {'0', 'NOT_FOUND', '0'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
local inst = f['mapInstanceId'] or '0'
if inst == '0' or inst == '' then return {'0', 'NO_MAP', '0'} end
redis.call('SADD', prefix .. 'map:occ:' .. inst, player)
redis.call('EXPIRE', prefix .. 'map:occ:' .. inst, 86400)
redis.call('HSET', pres_key, 'state', 'confirmed')
redis.call('HDEL', pres_key, 'parkedAt')
redis.call('ZREM', prefix .. 'map:idle', inst)
return {'1', 'OK', inst}
