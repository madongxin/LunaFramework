
local key = KEYS[1]
local token = ARGV[1]
local tid = ARGV[2]
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND', 'session not found'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['token'] or '') ~= token then
  return {'0', 'TOKEN_MISMATCH', 'fence mismatch'}
end
if (f['routeState'] or '') ~= 'TRANSFERRING' then
  return {'1', 'IDEMPOTENT', tostring(f['routeVersion'] or '0'), f['routeState'] or 'ONLINE'}
end
if tid ~= '' and (f['transferId'] or '') ~= tid then
  return {'0', 'TRANSFER_MISMATCH', 'transfer_id mismatch'}
end
redis.call('HSET', key, 'routeState', 'ONLINE')
redis.call('HDEL', key, 'transferId', 'transferToLogic', 'transferMapId', 'transferEpoch',
  'transferDeadline')
if KEYS[2] ~= nil and KEYS[2] ~= '' then redis.call('ZREM', KEYS[2], ARGV[3]) end
return {'1', 'OK', tostring(f['routeVersion'] or '0'), 'ONLINE'}
