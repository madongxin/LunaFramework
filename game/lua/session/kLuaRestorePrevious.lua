
local key = KEYS[1]
local expect_new = ARGV[1]
local old_token = ARGV[2]
local old_sid = ARGV[3]
local old_gen = ARGV[4]
local old_gw = ARGV[5]
local old_device = ARGV[6]
local old_logic = ARGV[7]
local old_map = ARGV[8]
local old_epoch = ARGV[9]
local old_rv = ARGV[10]
local old_server = ARGV[11]
local old_login = ARGV[12]
local ttl = tonumber(ARGV[13]) or 7200
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['token'] or '') ~= expect_new then
  return {'0', 'NOT_OWNER'}
end
if old_token == '' or old_sid == '' then
  redis.call('DEL', key)
  return {'1', 'DELETED'}
end
redis.call('HMSET', key,
  'token', old_token,
  'sessionId', old_sid,
  'generation', old_gen,
  'gatewayId', old_gw,
  'deviceId', old_device,
  'gamelogicInstanceId', old_logic,
  'mapInstanceId', old_map,
  'mapOwnerEpoch', old_epoch,
  'routeVersion', old_rv,
  'serverId', old_server,
  'loginTime', old_login,
  'state', 'ONLINE',
  'connectionId', '0',
  'disconnectDeadline', '0')
redis.call('EXPIRE', key, ttl)
return {'1', 'RESTORED'}
