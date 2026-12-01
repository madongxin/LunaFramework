
local key = KEYS[1]
local token = ARGV[1]
local expect_rv = tonumber(ARGV[2]) or 0
local from_logic = ARGV[3]
local to_logic = ARGV[4]
local map_id = ARGV[5]
local epoch = ARGV[6]
local tid = ARGV[7]
local gateway = ARGV[8]
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND', 'session not found'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['token'] or '') ~= token then
  return {'0', 'TOKEN_MISMATCH', 'fence mismatch'}
end
if (f['state'] or '') ~= 'ONLINE' and (f['state'] or '') ~= 'TRANSFERRING' then
  return {'0', 'BAD_STATE', 'session not ONLINE'}
end
local cur = tonumber(f['routeVersion'] or '0') or 0
if expect_rv ~= 0 and expect_rv ~= cur then
  return {'0', 'STALE_ROUTE', 'route_version mismatch', tostring(cur)}
end
if (f['routeState'] or '') == 'TRANSFERRING' then
  if tid ~= '' and (f['transferId'] or '') == tid then
    return {'1', 'IDEMPOTENT', tid, tostring(cur), 'TRANSFERRING'}
  end
  return {'0', 'IN_TRANSFER', 'already transferring', f['transferId'] or ''}
end
if from_logic ~= '' and (f['gamelogicInstanceId'] or '') ~= '' and
   (f['gamelogicInstanceId'] or '') ~= from_logic then
  return {'0', 'FROM_MISMATCH', 'from logic mismatch'}
end
if tid == '' then tid = to_logic .. ':' .. map_id .. ':' .. tostring(cur + 1) end
local now = tonumber(ARGV[9]) or 0
local ttl = tonumber(ARGV[10]) or 30
local dl = now + ttl
redis.call('HMSET', key,
  'routeState', 'TRANSFERRING',
  'transferId', tid,
  'transferToLogic', to_logic,
  'transferMapId', map_id,
  'transferEpoch', epoch,
  'transferDeadline', tostring(dl))
if gateway ~= '' then redis.call('HSET', key, 'gatewayId', gateway) end
if KEYS[2] ~= nil and KEYS[2] ~= '' then
  redis.call('ZADD', KEYS[2], dl, ARGV[11])
end
return {'1', 'OK', tid, tostring(cur), 'TRANSFERRING'}
