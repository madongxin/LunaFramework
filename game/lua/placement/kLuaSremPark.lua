
local occ = KEYS[1]
local pres = KEYS[2]
local prefix = ARGV[1]
local player = ARGV[2]
local now = tonumber(ARGV[3]) or 0
local removed = redis.call('SREM', occ, player)
if removed == 0 then return {'0', 'MISS'} end
local inst = string.match(occ, 'map:occ:(%d+)$') or '0'
if redis.call('EXISTS', pres) == 1 then
  redis.call('HSET', pres, 'state', 'parked', 'parkedAt', tostring(now))
end
local left = tonumber(redis.call('SCARD', occ)) or 0
if left == 0 and inst ~= '0' then
  redis.call('HSET', prefix .. 'map:inst:' .. inst, 'lastOccupiedAt', tostring(now))
  redis.call('ZADD', prefix .. 'map:idle', now, inst)
end
return {'1', 'OK', inst}
