
local key = KEYS[1]
local online = KEYS[2]
local grace_z = KEYS[3]
local pres = KEYS[4]
local token = ARGV[1]
local gen = ARGV[2]
local grace = tonumber(ARGV[3])
local now = tonumber(ARGV[4])
local ttl = tonumber(ARGV[5])
local player = ARGV[6]
local prefix = ARGV[7]
local function park_occ()
  if pres == nil or pres == '' or player == nil or player == '' then return end
  local rawp = redis.call('HGETALL', pres)
  if #rawp == 0 then return end
  local pf = {}
  for i = 1, #rawp, 2 do pf[rawp[i]] = rawp[i + 1] end
  if (pf['state'] or '') == 'parked' then return end
  local inst = pf['mapInstanceId'] or '0'
  if inst ~= '0' and inst ~= '' then
    redis.call('SREM', prefix .. 'map:occ:' .. inst, player)
    local n = tonumber(redis.call('SCARD', prefix .. 'map:occ:' .. inst)) or 0
    if n == 0 then
      redis.call('HSET', prefix .. 'map:inst:' .. inst, 'lastOccupiedAt', tostring(now))
      redis.call('ZADD', prefix .. 'map:idle', now, inst)
    end
  end
  redis.call('HSET', pres, 'state', 'parked', 'parkedAt', tostring(now))
end
local raw = redis.call('HGETALL', key)
if #raw == 0 then
  if online ~= nil and online ~= '' and player ~= '' then redis.call('SREM', online, player) end
  return {'0', 'NOT_FOUND'}
end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['token'] or '') ~= token or (f['generation'] or '') ~= gen then
  return {'0', 'STALE'}
end
local state = f['state'] or 'ONLINE'
if state ~= 'ONLINE' then
  if online ~= nil and online ~= '' and player ~= '' then redis.call('SREM', online, player) end
  return {'1', 'NOOP'}
end
local deadline = now + grace
redis.call('HMSET', key,
  'state', 'DISCONNECTED',
  'disconnectDeadline', tostring(deadline),
  'connectionId', '0')
redis.call('EXPIRE', key, ttl)
if online ~= nil and online ~= '' and player ~= '' then redis.call('SREM', online, player) end
if grace_z ~= nil and grace_z ~= '' and player ~= '' then redis.call('ZADD', grace_z, deadline, player) end
park_occ()
return {'1', 'OK', tostring(deadline)}
