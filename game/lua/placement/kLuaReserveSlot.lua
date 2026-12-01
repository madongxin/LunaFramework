
local pool_key = KEYS[1]
local idgen_key = KEYS[2]
local pres_key = KEYS[3]
local op_key = KEYS[4]
local prefix = ARGV[1]
local realm = ARGV[2]
local tpl = ARGV[3]
local player = ARGV[4]
local op = ARGV[5]
local capacity = tonumber(ARGV[6]) or 50
local want_id = ARGV[7]
local owner = ARGV[8]
local now = tonumber(ARGV[9])
local lease = tonumber(ARGV[10])
local healthy_csv = ARGV[11] or ''

local function pick_new_owner(new_id)
  local healthy = {}
  for token in string.gmatch(healthy_csv, '[^,]+') do
    healthy[#healthy + 1] = token
  end
  if owner ~= '' then
    for i = 1, #healthy do
      if healthy[i] == owner then
        return owner
      end
    end
  end
  if #healthy == 0 then
    return owner
  end
  local n = tonumber(new_id) or 0
  return healthy[(n % #healthy) + 1]
end

local function load_inst(id)
  local key = prefix .. 'map:inst:' .. tostring(id)
  local raw = redis.call('HGETALL', key)
  if #raw == 0 then return nil end
  local f = {}
  for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
  return {
    tostring(id), f['realmId'] or realm, f['mapTemplateId'] or tpl,
    f['ownerLogicServerId'] or '', f['ownerEpoch'] or '0',
    f['routeVersion'] or '0', f['state'] or 'CLOSED',
    f['updatedAt'] or '0', f['leaseUntil'] or '0'
  }
end

local function usable(L)
  return (L[7] or '') == 'READY' and (tonumber(L[9]) or 0) > now
end

local function occ_key(id)
  return prefix .. 'map:occ:' .. tostring(id)
end

local function pack(L, occ, idem)
  return {'1', 'OK', L[1], L[2], L[3], L[4], L[5], L[6], L[7], L[8], L[9],
          tostring(occ or 0), idem or '0'}
end

local function save_pres(id)
  redis.call('HMSET', pres_key,
    'mapInstanceId', tostring(id),
    'realmId', realm,
    'mapTemplateId', tpl,
    'state', 'reserved',
    'operationId', op)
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

local function try_join(id)
  local L = load_inst(id)
  if not L or not usable(L) then return nil, 'NOT_READY' end
  local ok = occ_key(id)
  if redis.call('SISMEMBER', ok, player) == 1 then
    return L, tonumber(redis.call('SCARD', ok))
  end
  local n = tonumber(redis.call('SCARD', ok)) or 0
  if n >= capacity then return nil, 'FULL' end
  redis.call('SADD', ok, player)
  redis.call('EXPIRE', ok, 86400)
  redis.call('ZREM', prefix .. 'map:idle', tostring(id))
  return L, n + 1
end

local existing = redis.call('HGET', pres_key, 'mapInstanceId')
if existing and existing ~= '' then
  local L, n = try_join(existing)
  if L then
    save_pres(existing)
    local R = pack(L, n, '1')
    cache_op(R)
    return R
  end
  redis.call('DEL', pres_key)
end

if want_id ~= '0' and want_id ~= '' then
  local L, n = try_join(want_id)
  if not L then
    if n == 'FULL' then return {'0', 'ERR_MAP_FULL', 'map instance full'} end
    return {'0', 'NOT_READY', 'map instance not joinable'}
  end
  save_pres(want_id)
  local R = pack(L, n, '0')
  cache_op(R)
  return R
end

local function pool_type(k)
  local t = redis.call('TYPE', k)
  if type(t) == 'table' then t = t['ok'] or '' end
  return t
end

-- 旧 SET 无序；迁到 ZSET，score=instance id（INCR 即创建序）
local function pool_ids()
  local t = pool_type(pool_key)
  if t == 'set' then
    local old = redis.call('SMEMBERS', pool_key)
    redis.call('DEL', pool_key)
    for _, id in ipairs(old) do
      redis.call('ZADD', pool_key, tonumber(id) or 0, tostring(id))
    end
  end
  return redis.call('ZRANGE', pool_key, 0, -1)
end

local members = pool_ids()
for _, id in ipairs(members) do
  local L, n = try_join(id)
  if L then
    save_pres(id)
    local R = pack(L, n, '0')
    cache_op(R)
    return R
  end
end

local id = redis.call('INCR', idgen_key)
local chosen = pick_new_owner(id)
local ikey = prefix .. 'map:inst:' .. tostring(id)
local lease_until = now + lease
redis.call('HMSET', ikey,
  'mapInstanceId', tostring(id),
  'realmId', realm,
  'mapTemplateId', tpl,
  'ownerLogicServerId', chosen,
  'ownerEpoch', '1',
  'routeVersion', '1',
  'state', 'READY',
  'updatedAt', tostring(now),
  'leaseUntil', tostring(lease_until))
redis.call('EXPIRE', ikey, 86400)
redis.call('ZADD', pool_key, id, tostring(id))
redis.call('EXPIRE', pool_key, 86400)
redis.call('SADD', occ_key(id), player)
redis.call('EXPIRE', occ_key(id), 86400)
save_pres(id)
local L = {tostring(id), realm, tpl, chosen, '1', '1', 'READY', tostring(now), tostring(lease_until)}
local R = pack(L, 1, '0')
cache_op(R)
return R
