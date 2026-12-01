
local key = KEYS[1]
local token = ARGV[1]
local logic = ARGV[2]
local map_id = ARGV[3]
local epoch = ARGV[4]
local want_rv = ARGV[5]
local gateway = ARGV[6]
local push = ARGV[7]
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND', 'session not found'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['token'] or '') ~= token then
  return {'0', 'TOKEN_MISMATCH', 'fence mismatch'}
end
local cur = tonumber(f['routeVersion'] or '0') or 0
local new_rv = tonumber(want_rv) or 0
if new_rv == 0 then new_rv = cur + 1 end
if new_rv < cur then
  return {'0', 'STALE_ROUTE', 'route_version stale'}
end
redis.call('HMSET', key,
  'gamelogicInstanceId', logic,
  'mapInstanceId', map_id,
  'mapOwnerEpoch', epoch,
  'routeVersion', tostring(new_rv))
if gateway ~= '' then redis.call('HSET', key, 'gatewayId', gateway) end
if push ~= '' then redis.call('HSET', key, 'pushEndpoint', push) end
return {'1', 'OK', tostring(new_rv)}
