
local pres_key = KEYS[1]
local want = ARGV[1]
local prefix = ARGV[2] or ''
if redis.call('EXISTS', pres_key) == 0 then return {'0', 'NOT_FOUND'} end
local inst = redis.call('HGET', pres_key, 'mapInstanceId') or '0'
if want ~= '0' and want ~= '' and inst ~= want then
  return {'0', 'MISMATCH'}
end
local player = string.match(pres_key, '(%d+)$') or ''
if inst ~= '0' and inst ~= '' and player ~= '' and prefix ~= '' then
  redis.call('SADD', prefix .. 'map:occ:' .. inst, player)
  redis.call('EXPIRE', prefix .. 'map:occ:' .. inst, 86400)
  redis.call('ZREM', prefix .. 'map:idle', inst)
end
redis.call('HSET', pres_key, 'state', 'confirmed')
redis.call('HDEL', pres_key, 'parkedAt')
return {'1', 'OK', inst}
