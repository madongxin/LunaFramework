
local key = KEYS[1]
local token = ARGV[1]
local tid = ARGV[2]
local to_logic = ARGV[3]
local map_id = ARGV[4]
local epoch = ARGV[5]
local gateway = ARGV[6]
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND', 'session not found'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['token'] or '') ~= token then
  return {'0', 'TOKEN_MISMATCH', 'fence mismatch'}
end
if (f['routeState'] or '') ~= 'TRANSFERRING' then
  -- 幂等：已提交且目标一致
  if (f['gamelogicInstanceId'] or '') == to_logic and (f['mapInstanceId'] or '') == map_id then
    return {'1', 'IDEMPOTENT', tostring(f['routeVersion'] or '0'), to_logic, map_id, epoch, 'ONLINE'}
  end
  return {'0', 'NOT_TRANSFERRING', 'not in TRANSFERRING'}
end
if (f['transferId'] or '') ~= tid then
  return {'0', 'TRANSFER_MISMATCH', 'transfer_id mismatch'}
end
local cur = tonumber(f['routeVersion'] or '0') or 0
local new_rv = cur + 1
redis.call('HMSET', key,
  'gamelogicInstanceId', to_logic,
  'mapInstanceId', map_id,
  'mapOwnerEpoch', epoch,
  'routeVersion', tostring(new_rv),
  'routeState', 'ONLINE')
redis.call('HDEL', key, 'transferId', 'transferToLogic', 'transferMapId', 'transferEpoch',
  'transferDeadline')
if KEYS[2] ~= nil and KEYS[2] ~= '' then redis.call('ZREM', KEYS[2], ARGV[7]) end
if gateway ~= '' then redis.call('HSET', key, 'gatewayId', gateway) end
return {'1', 'OK', tostring(new_rv), to_logic, map_id, epoch, 'ONLINE'}
