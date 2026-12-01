
local key = KEYS[1]
local now = tonumber(ARGV[1])
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
local state = f['state'] or ''
if state ~= 'READY' then
  return {'1', 'SKIP', f['state'] or '', f['leaseUntil'] or '0'}
end
local lease_until = tonumber(f['leaseUntil'] or '0') or 0
if lease_until > now then
  return {'0', 'LEASE_ACTIVE', 'still leased'}
end
redis.call('HMSET', key, 'state', 'RECOVERING', 'updatedAt', tostring(now),
           'leaseUntil', tostring(now))
return {'1', 'OK', 'RECOVERING', tostring(now)}
