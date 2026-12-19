
local key = KEYS[1]
-- 与删角互斥：检查与创建 Session 在同一个 Redis 原子区间内。
if redis.call('EXISTS', key .. ':deleting') ~= 0 then
  return {'0', 'ERR_CHARACTER_DELETING', 'character deletion in progress'}
end
local kick = tonumber(ARGV[1])
local device = ARGV[2]
local token = ARGV[3]
local session_id = ARGV[4]
local server_id = ARGV[5]
local login_time = ARGV[6]
local gateway_id = ARGV[7]
local logic_id = ARGV[8]
local map_id = ARGV[9]
local map_epoch = ARGV[10]
local route_version = ARGV[11]
local ttl = tonumber(ARGV[12])
local now = tonumber(ARGV[13])
local raw = redis.call('HGETALL', key)
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
local state = f['state']
local deadline = tonumber(f['disconnectDeadline'] or '0') or 0
if state == 'DISCONNECTED' and deadline > 0 and now > deadline then
  redis.call('DEL', key)
  f = {}
  state = nil
end
local old_gen = tonumber(f['generation'] or '0') or 0
local old_gw = f['gatewayId'] or ''
local old_sid = f['sessionId'] or ''
local old_token = f['token'] or ''
local old_device = f['deviceId'] or ''
local old_logic = f['gamelogicInstanceId'] or ''
local old_map = f['mapInstanceId'] or '0'
local old_epoch = f['mapOwnerEpoch'] or '0'
local old_rv = f['routeVersion'] or '0'
local old_server = f['serverId'] or '0'
local old_login = f['loginTime'] or '0'
local kicked = 0
if state ~= nil then
  kicked = 1
  if state == 'ONLINE' and kick == 0 and (f['deviceId'] or '') ~= device then
    return {'0', 'ALREADY_ONLINE', 'already logged in on another device'}
  end
end
local gen = 1
if old_gen > 0 then gen = old_gen + 1 end
redis.call('HMSET', key,
  'token', token,
  'sessionId', session_id,
  'serverId', server_id,
  'loginTime', login_time,
  'deviceId', device,
  'state', 'ONLINE',
  'gatewayId', gateway_id,
  'connectionId', '0',
  'generation', tostring(gen),
  'disconnectDeadline', '0',
  'gamelogicInstanceId', logic_id,
  'mapInstanceId', map_id,
  'mapOwnerEpoch', map_epoch,
  'routeVersion', route_version)
redis.call('EXPIRE', key, ttl)
return {'1', 'OK', tostring(gen), route_version, tostring(kicked), token, session_id, logic_id, map_id, map_epoch,
        old_gw, old_sid, tostring(old_gen), old_token, old_device, old_logic, old_map, old_epoch, old_rv,
        old_server, old_login}
