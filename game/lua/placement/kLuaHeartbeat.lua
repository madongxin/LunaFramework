
local key = KEYS[1]
local owner = ARGV[1]
local epoch = ARGV[2]
local now = tonumber(ARGV[3])
local lease = tonumber(ARGV[4])
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['ownerLogicServerId'] or '') ~= owner then return {'0', 'OWNER_MISMATCH'} end
if (f['ownerEpoch'] or '') ~= epoch then return {'0', 'EPOCH_MISMATCH'} end
local state = f['state'] or ''
-- RECOVERING 后旧 Owner 不得续租复活
if state ~= 'READY' then return {'0', 'BAD_STATE'} end
local lease_until = now + lease
redis.call('HMSET', key, 'leaseUntil', tostring(lease_until), 'updatedAt', tostring(now))
return {'1', 'OK', tostring(lease_until)}
