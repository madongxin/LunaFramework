
local pres_key = KEYS[1]
local prefix = ARGV[1]
local player = ARGV[2]
local now = tonumber(ARGV[3]) or 0
local f = {}
local raw = redis.call('HGETALL', pres_key)
if #raw == 0 then return {'1', 'OK', '0'} end
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
local inst = f['mapInstanceId'] or '0'
local op = f['operationId'] or ''
if inst ~= '0' and inst ~= '' then
  redis.call('SREM', prefix .. 'map:occ:' .. inst, player)
  local n = tonumber(redis.call('SCARD', prefix .. 'map:occ:' .. inst)) or 0
  if n == 0 then
    local ikey = prefix .. 'map:inst:' .. inst
    redis.call('HSET', ikey, 'lastOccupiedAt', tostring(now))
    redis.call('ZADD', prefix .. 'map:idle', now, inst)
  end
end
redis.call('DEL', pres_key)
if op ~= '' then
  redis.call('DEL', prefix .. 'map:op:' .. player .. ':' .. op)
end
return {'1', 'OK', inst}
