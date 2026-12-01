
local key = KEYS[1]
local token = ARGV[1]
local gateway_id = ARGV[2]
local connection_id = ARGV[3]
local ttl = tonumber(ARGV[4])
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['token'] or '') ~= token then
  return {'0', 'TOKEN_MISMATCH'}
end
redis.call('HMSET', key,
  'gatewayId', gateway_id,
  'connectionId', connection_id,
  'state', 'ONLINE',
  'disconnectDeadline', '0')
redis.call('EXPIRE', key, ttl)
return {'1', 'OK'}
