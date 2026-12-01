
local pres_key = KEYS[1]
local op_key = KEYS[2]
local prefix = ARGV[1]
local realm = ARGV[2]
local tpl = ARGV[3]
local player = ARGV[4]
local op = ARGV[5]
local want_line = tonumber(ARGV[6]) or 0
local soft = tonumber(ARGV[7]) or 200
local hard = tonumber(ARGV[8]) or 400
local now = tonumber(ARGV[9])
local lease = tonumber(ARGV[10]) or 30
local healthy_csv = ARGV[11] or ''
if realm == '' or realm == '0' then realm = '1' end
if soft < 1 then soft = 1 end
if hard < soft then hard = soft end
if want_line < 1 then return {'0', 'ERR_INVALID_ARGUMENT', 'line_no required'} end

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
    f['updatedAt'] or '0', f['leaseUntil'] or '0',
    f['kind'] or 'LINE', tonumber(f['lineNo'] or '0') or 0,
    tonumber(f['softCap'] or tostring(soft)) or soft,
    tonumber(f['hardCap'] or tostring(hard)) or hard
  }
end

local function cap_of(L, hint)
  if L and hint == hard then
    local key = prefix .. 'map:inst:' .. tostring(L[1])
    if tonumber(L[13]) ~= hard then
      redis.call('HSET', key, 'hardCap', tostring(hard))
      L[13] = hard
    end
    if soft > 0 and tonumber(L[12]) ~= soft then
      redis.call('HSET', key, 'softCap', tostring(soft))
      L[12] = soft
    end
    return hard
  end
  local stored = L and tonumber(L[13]) or hint
  if not stored or stored < 1 then stored = hint end
  local cap = hint
  if stored < cap then cap = stored end
  return cap
end

local function owner_alive(oid)
  if oid == nil or oid == '' then return false end
  for token in string.gmatch(healthy_csv, '[^,]+') do
    if token == oid then return true end
  end
  return false
end

local function pick_new_owner(new_id)
  local healthy = {}
  for token in string.gmatch(healthy_csv, '[^,]+') do
    healthy[#healthy + 1] = token
  end
  if #healthy == 0 then return '' end
  local n = tonumber(new_id) or 0
  return healthy[(n % #healthy) + 1]
end

-- 与 ReserveLine 一致：空线不续租，切线仍应进 READY 线并软续租。
local function ensure_ready(L)
  if not L or (L[7] or '') ~= 'READY' then return nil end
  if (tonumber(L[9]) or 0) > now then return L end
  local key = prefix .. 'map:inst:' .. tostring(L[1])
  local lease_until = now + lease
  if owner_alive(L[4]) then
    redis.call('HMSET', key, 'leaseUntil', tostring(lease_until), 'updatedAt', tostring(now),
               'state', 'READY')
    redis.call('EXPIRE', key, 86400)
    L[8] = tostring(now)
    L[9] = tostring(lease_until)
    return L
  end
  local epoch = (tonumber(L[5]) or 0) + 1
  local rv = (tonumber(L[6]) or 0) + 1
  local chosen = pick_new_owner(L[1])
  if chosen == '' then return nil end
  redis.call('HMSET', key,
    'ownerLogicServerId', chosen,
    'ownerEpoch', tostring(epoch),
    'routeVersion', tostring(rv),
    'state', 'READY',
    'updatedAt', tostring(now),
    'leaseUntil', tostring(lease_until))
  redis.call('EXPIRE', key, 86400)
  L[4] = chosen
  L[5] = tostring(epoch)
  L[6] = tostring(rv)
  L[8] = tostring(now)
  L[9] = tostring(lease_until)
  return L
end

local function occ_key(id)
  return prefix .. 'map:occ:' .. tostring(id)
end

local function pack(L, occ, idem)
  return {'1', 'OK', L[1], L[2], L[3], L[4], L[5], L[6], L[7], L[8], L[9],
          tostring(occ or 0), idem or '0', L[10] or 'LINE',
          tostring(L[11] or 0), tostring(L[12] or soft), tostring(L[13] or hard)}
end

local function save_pres(id)
  redis.call('HMSET', pres_key,
    'mapInstanceId', tostring(id),
    'realmId', realm,
    'mapTemplateId', tpl,
    'state', 'reserved',
    'operationId', op,
    'kind', 'LINE')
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

local old_id = redis.call('HGET', pres_key, 'mapInstanceId')
if not old_id or old_id == '' then
  return {'0', 'ERR_NOT_ON_MAP', 'not on a line'}
end
local old = load_inst(old_id)
if not old or (old[10] or '') ~= 'LINE' then
  return {'0', 'ERR_NOT_ON_MAP', 'not on a line instance'}
end
if (old[3] or '') ~= tpl then
  return {'0', 'ERR_INVALID_ARGUMENT', 'template mismatch'}
end
if tonumber(old[11]) == want_line then
  local cur = ensure_ready(old) or old
  local n = tonumber(redis.call('SCARD', occ_key(old_id))) or 0
  local R = pack(cur, n, '1')
  cache_op(R)
  return R
end

local line_realm = tostring(old[2] or realm)
if line_realm == '' or line_realm == '0' then line_realm = realm end
local lkey = prefix .. 'map:line:' .. line_realm .. ':' .. tpl .. ':' .. tostring(want_line)
local lines_key = prefix .. 'map:lines:' .. line_realm .. ':' .. tpl
local target = redis.call('GET', lkey)
if not target or target == '' then
  local ids = redis.call('ZRANGE', lines_key, 0, -1)
  for _, cand in ipairs(ids) do
    local L = ensure_ready(load_inst(cand))
    if L and (tonumber(L[11]) or 0) == want_line then
      target = tostring(L[1])
      redis.call('SET', lkey, target)
      break
    end
  end
end
if not target or target == '' then
  return {'0', 'ERR_MAP_NO_LINE', 'map line not found'}
end
redis.call('EXPIRE', lkey, 86400)
redis.call('EXPIRE', lines_key, 86400)
local rawL = load_inst(target)
local L = ensure_ready(rawL)
if not L then
  if rawL and (rawL[7] or '') == 'DRAINING' then
    return {'0', 'ERR_MAP_DRAINING', 'map line draining'}
  end
  return {'0', 'ERR_MAP_NOT_READY', 'map line not joinable'}
end
local ok = occ_key(target)
if redis.call('SISMEMBER', ok, player) == 0 then
  local n = tonumber(redis.call('SCARD', ok)) or 0
  if n >= cap_of(L, hard) then return {'0', 'ERR_MAP_LINE_FULL', 'map line full'} end
  redis.call('SADD', ok, player)
  redis.call('EXPIRE', ok, 86400)
  redis.call('ZREM', prefix .. 'map:idle', tostring(target))
end
redis.call('SREM', occ_key(old_id), player)
local left = tonumber(redis.call('SCARD', occ_key(old_id))) or 0
if left == 0 then
  redis.call('HSET', prefix .. 'map:inst:' .. old_id, 'lastOccupiedAt', tostring(now))
  redis.call('ZADD', prefix .. 'map:idle', now, old_id)
end
save_pres(target)
local occ = tonumber(redis.call('SCARD', ok)) or 0
local R = pack(L, occ, '0')
cache_op(R)
return R
