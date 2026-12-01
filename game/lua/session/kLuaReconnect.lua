
local key = KEYS[1]
local sid = ARGV[1]
local ticket = ARGV[2]
local new_token = ARGV[3]
local ttl = tonumber(ARGV[4])
local now = tonumber(ARGV[5])
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND', 'session not found'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
local state = f['state'] or 'ONLINE'
local deadline = tonumber(f['disconnectDeadline'] or '0') or 0
if state == 'DISCONNECTED' and deadline > 0 and now > deadline then
  redis.call('DEL', key)
  return {'0', 'GRACE_EXPIRED', 'reconnect grace expired'}
end
if state ~= 'DISCONNECTED' and state ~= 'ONLINE' then
  return {'0', 'BAD_STATE', 'session not reconnectable'}
end
if (f['sessionId'] or '') ~= sid then
  return {'0', 'SID_MISMATCH', 'session_id mismatch'}
end
if (f['token'] or '') ~= ticket then
  return {'0', 'TICKET_MISMATCH', 'reconnect_ticket mismatch'}
end
local gen = (tonumber(f['generation'] or '0') or 0) + 1
local rv = (tonumber(f['routeVersion'] or '0') or 0) + 1
redis.call('HMSET', key,
  'token', new_token,
  'generation', tostring(gen),
  'state', 'ONLINE',
  'disconnectDeadline', '0',
  'connectionId', '0',
  'gatewayId', '',
  'routeVersion', tostring(rv))
redis.call('EXPIRE', key, ttl)
return {'1', 'OK', new_token, f['sessionId'] or '', tostring(gen),
        f['gamelogicInstanceId'] or '', f['mapInstanceId'] or '0',
        f['mapOwnerEpoch'] or '0', tostring(rv)}
