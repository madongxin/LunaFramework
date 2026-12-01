
local key = KEYS[1]
local now = tonumber(ARGV[1])
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
-- 崩溃恢复：标记 RECOVERING 并立刻让 lease 失效，阻止旧 Owner Heartbeat 复活
redis.call('HMSET', key, 'state', 'RECOVERING', 'updatedAt', tostring(now),
           'leaseUntil', tostring(now))
redis.call('EXPIRE', key, 86400)
return {'1', 'OK', string.match(key, '(%d+)$') or '0', f['realmId'] or '0', f['mapTemplateId'] or '0',
        f['ownerLogicServerId'] or '', f['ownerEpoch'] or '0', f['routeVersion'] or '0',
        'RECOVERING', tostring(now), tostring(now)}
