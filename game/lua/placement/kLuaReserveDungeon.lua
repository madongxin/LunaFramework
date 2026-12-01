
local pres_key = KEYS[1]
local op_key = KEYS[2]
local prefix = ARGV[1]
local player = ARGV[2]
local op = ARGV[3]
local want_id = ARGV[4]
local now = tonumber(ARGV[5]) or 0

local function load_inst(id)
  local key = prefix .. 'map:inst:' .. tostring(id)
  local raw = redis.call('HGETALL', key)
  if #raw == 0 then return nil end
  local f = {}
  for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
  return {
    tostring(id), f['realmId'] or '0', f['mapTemplateId'] or '0',
    f['ownerLogicServerId'] or '', f['ownerEpoch'] or '0',
    f['routeVersion'] or '0', f['state'] or 'CLOSED',
    f['updatedAt'] or '0', f['leaseUntil'] or '0',
    f['kind'] or 'DUNGEON',
    tonumber(f['softCap'] or '5') or 5,
    tonumber(f['hardCap'] or '5') or 5
  }
end

local function pack(L, occ, idem)
  return {'1', 'OK', L[1], L[2], L[3], L[4], L[5], L[6], L[7], L[8], L[9],
          tostring(occ or 0), idem or '0', L[10] or 'DUNGEON', '0',
          tostring(L[11] or 5), tostring(L[12] or 5)}
end

local function save_pres(id)
  redis.call('HMSET', pres_key,
    'mapInstanceId', tostring(id),
    'state', 'reserved',
    'operationId', op,
    'kind', 'DUNGEON')
  redis.call('EXPIRE', pres_key, 86400)
end

local function cache_op(reply)
  if op == nil or op == '' then return end
  local enc = table.concat(reply, '\t')
  redis.call('SET', op_key, enc, 'EX', 600)
end

if op ~= '' then
  local cached = redis.call('GET', op_key)
  if cached then
    local R = {}
    for token in string.gmatch(cached, '[^\t]+') do
      R[#R + 1] = token
    end
    if #R >= 3 then
      R[13] = '1'
      return R
    end
  end
end

if want_id == '0' or want_id == '' then
  return {'0', 'ERR_DUNGEON_CREATE_FORBIDDEN', 'create dungeon first'}
end

local L = load_inst(want_id)
if not L then
  return {'0', 'ERR_DUNGEON_NOT_FOUND', 'dungeon not found'}
end
if (L[7] or '') == 'CLOSED' then
  return {'0', 'ERR_DUNGEON_NOT_FOUND', 'dungeon closed'}
end
if (L[10] or '') ~= 'DUNGEON' then
  return {'0', 'ERR_DUNGEON_NOT_FOUND', 'not a dungeon'}
end
if (L[7] or '') ~= 'READY' or (tonumber(L[9]) or 0) <= now then
  return {'0', 'NOT_READY', 'dungeon not joinable'}
end
local mkey = prefix .. 'map:members:' .. tostring(want_id)
if redis.call('SISMEMBER', mkey, player) ~= 1 then
  return {'0', 'ERR_DUNGEON_NOT_MEMBER', 'not a dungeon member'}
end
local occ = prefix .. 'map:occ:' .. tostring(want_id)
if redis.call('SISMEMBER', occ, player) ~= 1 then
  local n = tonumber(redis.call('SCARD', occ)) or 0
  local hard = tonumber(L[12]) or 5
  if n >= hard then
    return {'0', 'ERR_MAP_FULL', 'dungeon full'}
  end
  redis.call('SADD', occ, player)
  redis.call('EXPIRE', occ, 86400)
end
local old_id = redis.call('HGET', pres_key, 'mapInstanceId')
if old_id and old_id ~= '' and old_id ~= want_id then
  redis.call('SREM', prefix .. 'map:occ:' .. old_id, player)
  local left = tonumber(redis.call('SCARD', prefix .. 'map:occ:' .. old_id)) or 0
  if left == 0 then
    redis.call('HSET', prefix .. 'map:inst:' .. old_id, 'lastOccupiedAt', tostring(now))
    redis.call('ZADD', prefix .. 'map:idle', now, old_id)
  end
end
redis.call('ZREM', prefix .. 'map:idle', tostring(want_id))
save_pres(want_id)
local n = tonumber(redis.call('SCARD', occ)) or 0
local R = pack(L, n, '0')
cache_op(R)
return R
