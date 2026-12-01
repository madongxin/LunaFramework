
local key = KEYS[1]
local sid = ARGV[1]
local fence = ARGV[2]
local gen = ARGV[3]
local deadline = tonumber(ARGV[4]) or 0
local now = tonumber(ARGV[5]) or 0
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'NOT_FOUND'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['state'] or '') ~= 'DISCONNECTED' then return {'STALE_SNAPSHOT'} end
if (f['sessionId'] or '') ~= sid then return {'STALE_SNAPSHOT'} end
if (f['token'] or '') ~= fence then return {'STALE_SNAPSHOT'} end
if (f['generation'] or '0') ~= gen then return {'STALE_SNAPSHOT'} end
local dl = tonumber(f['disconnectDeadline'] or '0') or 0
if dl > 0 and now <= dl then return {'NOT_DUE'} end
if deadline > 0 and now <= deadline then return {'NOT_DUE'} end
redis.call('DEL', key)
return {'EXPIRED_AND_DELETED'}
