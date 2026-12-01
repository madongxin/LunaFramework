
local key = KEYS[1]
local new_owner = ARGV[1]
local expect_epoch = ARGV[2]
local now = tonumber(ARGV[3])
local lease = tonumber(ARGV[4])
local idem = ARGV[5]
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND', 'not found'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if idem ~= '' and (f['lastMigrateIdem'] or '') == idem then
  return {'1', 'OK', f['mapInstanceId'] or '0', f['realmId'] or '0', f['mapTemplateId'] or '0',
          f['ownerLogicServerId'] or '', f['ownerEpoch'] or '0', f['routeVersion'] or '0',
          f['state'] or 'READY', f['updatedAt'] or '0', f['leaseUntil'] or '0'}
end
local state = f['state'] or 'READY'
if state == 'CLOSED' then return {'0', 'CLOSED', 'closed'} end
local lease_until_cur = tonumber(f['leaseUntil'] or '0') or 0
-- READY 且 lease 仍有效禁止热迁；DRAINING/RECOVERING/FROZEN 允许换 Owner
if state == 'READY' and lease_until_cur > now then
  return {'0', 'LEASE_ACTIVE', 'owner lease still active'}
end
local epoch = tonumber(f['ownerEpoch'] or '0') or 0
if expect_epoch ~= '0' and epoch ~= tonumber(expect_epoch) then
  return {'0', 'EPOCH_MISMATCH', 'expect epoch mismatch'}
end
local new_epoch = epoch + 1
local rv = (tonumber(f['routeVersion'] or '0') or 0) + 1
local lease_until = now + lease
redis.call('HMSET', key,
  'state', 'READY',
  'ownerLogicServerId', new_owner,
  'ownerEpoch', tostring(new_epoch),
  'routeVersion', tostring(rv),
  'updatedAt', tostring(now),
  'leaseUntil', tostring(lease_until),
  'lastMigrateIdem', idem)
redis.call('EXPIRE', key, 86400)
return {'1', 'OK', redis.call('HGET', key, 'mapInstanceId') or string.match(key, '(%d+)$') or '0',
        f['realmId'] or '0', f['mapTemplateId'] or '0', new_owner, tostring(new_epoch),
        tostring(rv), 'READY', tostring(now), tostring(lease_until)}
