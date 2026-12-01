
local old_r = KEYS[1]
local new_a = KEYS[2]
local new_r = KEYS[3]
local pkey = KEYS[4]
local pid = ARGV[1]
local aid = ARGV[2]
local a_ttl = tonumber(ARGV[3]) or 3600
local r_ttl = tonumber(ARGV[4]) or 604800
local issued = ARGV[5]
local raw = redis.call('HGETALL', old_r)
if #raw == 0 then return {'TOKEN_ALREADY_ROTATED'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['playerId'] or '') ~= pid then return {'PLAYER_MISMATCH'} end
redis.call('DEL', old_r)
redis.call('HMSET', new_a, 'playerId', pid, 'accountId', aid, 'issuedAt', issued)
redis.call('EXPIRE', new_a, a_ttl)
redis.call('HMSET', new_r, 'playerId', pid, 'accountId', aid, 'issuedAt', issued)
redis.call('EXPIRE', new_r, r_ttl)
redis.call('HMSET', pkey, 'accessDig', new_a, 'refreshDig', new_r)
redis.call('EXPIRE', pkey, r_ttl)
return {'OK'}
