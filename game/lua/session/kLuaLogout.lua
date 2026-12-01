
local key = KEYS[1]
local token = ARGV[1]
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'1', 'ALREADY_OFFLINE'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if token ~= '' and (f['token'] or '') ~= token then
  return {'0', 'TOKEN_MISMATCH', 'token mismatch'}
end
redis.call('DEL', key)
return {'1', 'OK'}
