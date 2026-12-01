
local key = KEYS[1]
local now = tonumber(ARGV[1])
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND', 'not found'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
local state = f['state'] or ''
if state == 'CLOSED' then return {'0', 'CLOSED', 'closed'} end
if state ~= 'READY' and state ~= 'DRAINING' then
  return {'0', 'BAD_STATE', 'cannot drain'}
end
redis.call('HMSET', key, 'state', 'DRAINING', 'updatedAt', tostring(now),
           'leaseUntil', tostring(now))
redis.call('EXPIRE', key, 86400)
return {'1', 'OK', f['mapInstanceId'] or '0', f['realmId'] or '0',
        f['mapTemplateId'] or '0', f['ownerLogicServerId'] or '',
        f['ownerEpoch'] or '0', f['routeVersion'] or '0', 'DRAINING',
        tostring(now), tostring(now), '0', '0',
        f['kind'] or '', f['lineNo'] or '0', f['softCap'] or '0', f['hardCap'] or '0'}
