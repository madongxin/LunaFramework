
local key = KEYS[1]
local new_token = ARGV[1]
local ttl = tonumber(ARGV[2]) or 7200
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND', 'session not found'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
local gen = (tonumber(f['generation'] or '0') or 0) + 1
redis.call('HMSET', key,
  'token', new_token,
  'generation', tostring(gen),
  'connectionId', '0')
redis.call('EXPIRE', key, ttl)
return {'1', 'OK', tostring(gen), f['gatewayId'] or '', f['token'] or '', f['sessionId'] or '',
        tostring((tonumber(f['generation'] or '0') or 0))}
