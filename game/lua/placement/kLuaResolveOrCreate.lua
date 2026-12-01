
local tpl_key = KEYS[1]
local idgen_key = KEYS[2]
local prefix = ARGV[1]
local realm = ARGV[2]
local tpl = ARGV[3]
local owner = ARGV[4]
local now = tonumber(ARGV[5])
local lease = tonumber(ARGV[6])
local force_new = tonumber(ARGV[7])
local want_id = ARGV[8]
local healthy_csv = ARGV[9] or ''

local function load_inst(id)
  local key = prefix .. 'map:inst:' .. id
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

local function owner_alive(id)
  if id == nil or id == '' or healthy_csv == '' then return false end
  for token in string.gmatch(healthy_csv, '[^,]+') do
    if token == id then return true end
  end
  return false
end

-- 显式 preferred（ARGV owner）仍健康则用；否则 idgen % |healthy|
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

local function usable(L)
  local state = L[7] or ''
  local lease_until = tonumber(L[9]) or 0
  return state == 'READY' and lease_until > now
end

local function reclaim(id, L)
  local key = prefix .. 'map:inst:' .. tostring(id)
  local epoch = tonumber(L[5]) or 0
  local rv = (tonumber(L[6]) or 0) + 1
  local new_epoch = epoch + 1
  local lease_until = now + lease
  local realm_v = L[2] or realm
  local tpl_v = L[3] or tpl
  local chosen = pick_new_owner(id)
  redis.call('HMSET', key,
    'mapInstanceId', tostring(id),
    'realmId', tostring(realm_v),
    'mapTemplateId', tostring(tpl_v),
    'ownerLogicServerId', chosen,
    'ownerEpoch', tostring(new_epoch),
    'routeVersion', tostring(rv),
    'state', 'READY',
    'updatedAt', tostring(now),
    'leaseUntil', tostring(lease_until))
  redis.call('EXPIRE', key, 86400)
  return {'1', 'OK', tostring(id), tostring(realm_v), tostring(tpl_v), chosen,
          tostring(new_epoch), tostring(rv), 'READY', tostring(now), tostring(lease_until)}
end

local function soft_renew(L)
  local key = prefix .. 'map:inst:' .. tostring(L[1])
  local lease_until = now + lease
  redis.call('HMSET', key, 'leaseUntil', tostring(lease_until), 'updatedAt', tostring(now),
             'state', 'READY')
  redis.call('EXPIRE', key, 86400)
  return {'1', 'OK', L[1], L[2], L[3], L[4], L[5], L[6], 'READY', tostring(now), tostring(lease_until)}
end

local function return_or_reclaim(L)
  if usable(L) then
    return {'1', 'OK', L[1], L[2], L[3], L[4], L[5], L[6], L[7], L[8], L[9]}
  end
  local state = L[7] or ''
  if state == 'CLOSED' then
    return nil
  end
  -- READY+过期：存活 Owner 软续租；死亡 Owner 硬 reclaim（升 epoch/route，换健康 Owner）
  if state == 'READY' then
    if owner_alive(L[4]) then
      return soft_renew(L)
    end
    return reclaim(L[1], L)
  end
  return reclaim(L[1], L)
end

if want_id ~= '0' and want_id ~= '' then
  local L = load_inst(want_id)
  if not L then return {'0', 'NOT_FOUND', 'map instance not found'} end
  if usable(L) then
    return {'1', 'OK', L[1], L[2], L[3], L[4], L[5], L[6], L[7], L[8], L[9]}
  end
  if (L[7] or '') == 'CLOSED' then return {'0', 'CLOSED', 'closed'} end
  if (L[7] or '') == 'READY' then
    if owner_alive(L[4]) then
      return soft_renew(L)
    end
    return reclaim(want_id, L)
  end
  return reclaim(want_id, L)
end

if force_new == 0 and tpl_key ~= '' then
  local existing = redis.call('GET', tpl_key)
  if existing then
    local L = load_inst(existing)
    if L then
      local R = return_or_reclaim(L)
      if R then return R end
      -- CLOSED：删索引后重建
      redis.call('DEL', tpl_key)
    else
      -- 孤儿索引（inst 已过期/删除）：清掉再创建，避免后续返回幽灵 id
      redis.call('DEL', tpl_key)
    end
  end
end

local id = redis.call('INCR', idgen_key)
local chosen = pick_new_owner(id)
local ikey = prefix .. 'map:inst:' .. tostring(id)
local lease_until = now + lease
local function write_new_inst()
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
end
write_new_inst()
if force_new == 0 and tpl_key ~= '' then
  redis.call('SET', tpl_key, tostring(id), 'NX')
  redis.call('EXPIRE', tpl_key, 86400)
  local canonical = redis.call('GET', tpl_key)
  if canonical and canonical ~= tostring(id) then
    redis.call('DEL', ikey)
    local L = load_inst(canonical)
    if L then
      local R = return_or_reclaim(L)
      if R then return R end
      -- CLOSED race：覆盖索引到本 id 并重建记录
      redis.call('SET', tpl_key, tostring(id))
      redis.call('EXPIRE', tpl_key, 86400)
      write_new_inst()
    else
      -- 并发窗口内 canonical 变孤儿：认领本 id，禁止返回已 DEL 的幽灵记录
      redis.call('SET', tpl_key, tostring(id))
      redis.call('EXPIRE', tpl_key, 86400)
      write_new_inst()
    end
  end
end
return {'1', 'OK', tostring(id), realm, tpl, chosen, '1', '1', 'READY', tostring(now), tostring(lease_until)}
