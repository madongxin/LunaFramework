
local lines_key = KEYS[1]
local idgen_key = KEYS[2]
local pres_key = KEYS[3]
local op_key = KEYS[4]
local prefix = ARGV[1]
local realm = ARGV[2]
local tpl = ARGV[3]
local player = ARGV[4]
local op = ARGV[5]
local soft = tonumber(ARGV[6]) or 200
local hard = tonumber(ARGV[7]) or 400
local max_lines = tonumber(ARGV[8]) or 8
local want_id = ARGV[9]
local want_line = tonumber(ARGV[10]) or 0
local owner = ARGV[11]
local now = tonumber(ARGV[12])
local lease = tonumber(ARGV[13])
local healthy_csv = ARGV[14] or ''
local empty_delay = tonumber(ARGV[15]) or 300
local min_lines = tonumber(ARGV[16]) or 1
local qtok = ARGV[17] or ''
if soft < 1 then soft = 1 end
if hard < soft then hard = soft end
if max_lines < 1 then max_lines = 1 end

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

-- 按本次请求的硬顶收人。旧线上记下的 400 或更小的值都改成这次的硬顶，避免卡在 100 进不满。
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

-- 新线/回收：选占用最少的健康 Logic，避免 instance_id 取模把 1/3 线都堆到 gl-0。
local function pick_new_owner()
  local healthy = {}
  for token in string.gmatch(healthy_csv, '[^,]+') do
    healthy[#healthy + 1] = token
  end
  if #healthy == 0 then return owner end
  if #healthy == 1 then return healthy[1] end
  local load, nlines = {}, {}
  for i = 1, #healthy do
    load[healthy[i]] = 0
    nlines[healthy[i]] = 0
  end
  local members = redis.call('ZRANGE', lines_key, 0, -1)
  for _, id in ipairs(members) do
    local L = load_inst(id)
    if L and (L[7] or '') == 'READY' then
      local oid = L[4] or ''
      if load[oid] ~= nil then
        local n = tonumber(redis.call('SCARD', prefix .. 'map:occ:' .. tostring(id))) or 0
        load[oid] = load[oid] + n
        nlines[oid] = nlines[oid] + 1
      end
    end
  end
  local best = healthy[1]
  for i = 2, #healthy do
    local a = healthy[i]
    local la, lb = load[a] or 0, load[best] or 0
    local na, nb = nlines[a] or 0, nlines[best] or 0
    if la < lb or (la == lb and na < nb) then
      best = a
    end
  end
  return best
end

local function owner_alive(oid)
  if oid == nil or oid == '' then return false end
  for token in string.gmatch(healthy_csv, '[^,]+') do
    if token == oid then return true end
  end
  return false
end

-- 空线 Logic 不续租，30s 后 lease 过期。进线仍应进 READY 线并软续租，
-- 否则系统选线会跳过 1 线再开 2/3/4…（分线列表出现空的前线）。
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

local function line_key(n)
  return prefix .. 'map:line:' .. realm .. ':' .. tpl .. ':' .. tostring(n)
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

-- 线号指针只在创建时写入。进图时若指针空或仍指向本实例，则补回并续期，
-- 避免 TTL 到期或误删后，指定分线找不到仍 READY 的实例。
local function touch_line(L)
  local ln = tonumber(L[11]) or 0
  if ln <= 0 then return end
  local lk = line_key(ln)
  local cur = redis.call('GET', lk)
  local id = tostring(L[1])
  if not cur or cur == '' or cur == id then
    redis.call('SET', lk, id)
    redis.call('EXPIRE', lk, 86400)
  end
  redis.call('EXPIRE', lines_key, 86400)
end

local function try_join(id, cap)
  local L = ensure_ready(load_inst(id))
  if not L then return nil, 'NOT_READY' end
  cap = cap_of(L, cap)
  local ok = occ_key(id)
  if redis.call('SISMEMBER', ok, player) == 1 then
    touch_line(L)
    return L, tonumber(redis.call('SCARD', ok))
  end
  local n = tonumber(redis.call('SCARD', ok)) or 0
  if n >= cap then return nil, 'FULL' end
  redis.call('SADD', ok, player)
  redis.call('EXPIRE', ok, 86400)
  redis.call('ZREM', prefix .. 'map:idle', tostring(id))
  touch_line(L)
  return L, n + 1
end

if qtok ~= '' then
  local tkey = prefix .. 'map:qtok:' .. qtok
  local traw = redis.call('HGETALL', tkey)
  if #traw == 0 then return {'0', 'ERR_QUEUE_INVALID', 'queue token invalid'} end
  local tf = {}
  for i = 1, #traw, 2 do tf[traw[i]] = traw[i + 1] end
  if (tf['player'] or '') ~= player then
    return {'0', 'ERR_QUEUE_INVALID', 'queue token player mismatch'}
  end
  local qline = tonumber(tf['lineNo'] or '0') or 0
  if qline < 1 then return {'0', 'ERR_QUEUE_INVALID', 'queue token line'} end
  local qkey = prefix .. 'map:queue:' .. realm .. ':' .. tpl .. ':' .. tostring(qline)
  local rank = redis.call('ZRANK', qkey, player)
  if rank == false then return {'0', 'ERR_QUEUE_INVALID', 'not in queue'} end
  if tonumber(rank) ~= 0 then
    return {'0', 'ERR_QUEUE_NOT_READY', 'queue not head'}
  end
  local qid = redis.call('GET', line_key(qline))
  if not qid or qid == '' then return {'0', 'ERR_MAP_NO_LINE', 'queue line gone'} end
  local L, n = try_join(qid, hard)
  if not L then
    if n == 'FULL' then return {'0', 'ERR_MAP_LINE_FULL', 'map line full'} end
    return {'0', 'ERR_MAP_NOT_READY', 'map line not joinable'}
  end
  redis.call('ZREM', qkey, player)
  redis.call('DEL', tkey)
  redis.call('DEL', prefix .. 'map:qplayer:' .. player)
  save_pres(qid)
  local R = pack(L, n, '0')
  cache_op(R)
  return R
end

local existing = redis.call('HGET', pres_key, 'mapInstanceId')
if existing and existing ~= '' then
  local L, n = try_join(existing, hard)
  if L then
    save_pres(existing)
    local R = pack(L, n, '1')
    cache_op(R)
    return R
  end
  redis.call('DEL', pres_key)
end

if want_id ~= '0' and want_id ~= '' then
  -- 指定线/指定实例：钉死该房，满硬顶才拒绝（禁止静默换线）
  if want_line > 0 then
    local L, n = try_join(want_id, hard)
    if not L then
      if n == 'FULL' then return {'0', 'ERR_MAP_FULL', 'map instance full'} end
      return {'0', 'NOT_READY', 'map instance not joinable'}
    end
    save_pres(want_id)
    local R = pack(L, n, '0')
    cache_op(R)
    return R
  end
  -- 系统选线（line_no=0）：客户端回传的 instance 只当提示，满软顶则继续开新线
  local L, n = try_join(want_id, soft)
  if L then
    save_pres(want_id)
    local R = pack(L, n, '0')
    cache_op(R)
    return R
  end
end

if want_line > 0 then
  local id = redis.call('GET', line_key(want_line))
  if not id or id == '' then
    local ids = redis.call('ZRANGE', lines_key, 0, -1)
    for _, cand in ipairs(ids) do
      local L = ensure_ready(load_inst(cand))
      if L and (tonumber(L[11]) or 0) == want_line then
        id = tostring(L[1])
        redis.call('SET', line_key(want_line), id)
        redis.call('EXPIRE', line_key(want_line), 86400)
        redis.call('EXPIRE', lines_key, 86400)
        break
      end
    end
  end
  if not id or id == '' then
    return {'0', 'ERR_MAP_NO_LINE', 'map line not found'}
  end
  local L, n = try_join(id, hard)
  if not L then
    if n == 'FULL' then return {'0', 'ERR_MAP_LINE_FULL', 'map line full'} end
    return {'0', 'NOT_READY', 'map line not joinable'}
  end
  save_pres(id)
  local R = pack(L, n, '0')
  cache_op(R)
  return R
end

local function line_ids()
  return redis.call('ZRANGE', lines_key, 0, -1)
end

local members = line_ids()
local cand = {}
local under_hard_id, under_hard_n, under_hard_line = nil, nil, nil
local used = {}
local live = 0
for _, id in ipairs(members) do
  local L = load_inst(id)
  if L and (L[7] or '') == 'READY' then
    live = live + 1
    local n = tonumber(redis.call('SCARD', occ_key(id))) or 0
    local ln = tonumber(L[11]) or 0
    if ln > 0 then used[ln] = true end
    if n < soft then
      cand[#cand + 1] = {id, n, ln}
    end
    local ceiling = cap_of(L, hard)
    if n < ceiling then
      if under_hard_id == nil or n < under_hard_n or (n == under_hard_n and ln < under_hard_line) then
        under_hard_id, under_hard_n, under_hard_line = id, n, ln
      end
    end
  elseif L then
    local st = L[7] or ''
    local ln = tonumber(L[11]) or 0
    -- CLOSED 不得占线号，否则系统选线会跳过 1 线直接开 2 线
      if st == 'CLOSED' then
        redis.call('ZREM', lines_key, id)
        if ln > 0 then
          local lk = line_key(ln)
          local cur = redis.call('GET', lk)
          if cur == id then redis.call('DEL', lk) end
        end
    elseif ln > 0 then
      used[ln] = true
    end
  end
end
table.sort(cand, function(a, b)
  if a[2] ~= b[2] then return a[2] < b[2] end
  return a[3] < b[3]
end)
for i = 1, #cand do
  local L, n = try_join(cand[i][1], soft)
  if L then
    save_pres(cand[i][1])
    local R = pack(L, n, '0')
    cache_op(R)
    return R
  end
end

if live >= max_lines then
  if under_hard_id then
    local L, n = try_join(under_hard_id, hard)
    if L then
      save_pres(under_hard_id)
      local R = pack(L, n, '0')
      cache_op(R)
      return R
    end
  end
  return {'0', 'ERR_MAP_LINE_LIMIT', 'map line limit'}
end

local new_line = 0
for i = 1, max_lines do
  if not used[i] then new_line = i break end
end
if new_line == 0 then
  if under_hard_id then
    local L, n = try_join(under_hard_id, hard)
    if L then
      save_pres(under_hard_id)
      local R = pack(L, n, '0')
      cache_op(R)
      return R
    end
  end
  return {'0', 'ERR_MAP_LINE_LIMIT', 'map line limit'}
end

local id, lkey, nx
for _ = 1, max_lines do
  id = redis.call('INCR', idgen_key)
  lkey = line_key(new_line)
  nx = redis.call('SET', lkey, tostring(id), 'NX')
  if nx then break end
  local win = redis.call('GET', lkey)
  if win and win ~= '' then
    local L, n = try_join(win, soft)
    if L then
      save_pres(win)
      local R = pack(L, n, '0')
      cache_op(R)
      return R
    end
    local wst = redis.call('HGET', prefix .. 'map:inst:' .. tostring(win), 'state')
    if not wst or wst == '' or wst == 'CLOSED' then
      redis.call('DEL', lkey)
    else
      used[new_line] = true
      new_line = 0
      for i = 1, max_lines do
        if not used[i] then new_line = i break end
      end
    end
  else
    used[new_line] = true
    new_line = 0
    for i = 1, max_lines do
      if not used[i] then new_line = i break end
    end
  end
  if new_line == 0 then
    if under_hard_id then
      local L, n = try_join(under_hard_id, hard)
      if L then
        save_pres(under_hard_id)
        local R = pack(L, n, '0')
        cache_op(R)
        return R
      end
    end
    return {'0', 'ERR_MAP_LINE_LIMIT', 'map line create race'}
  end
end
if not nx then
  return {'0', 'ERR_MAP_LINE_LIMIT', 'map line create race'}
end
local chosen = pick_new_owner(id)
redis.call('EXPIRE', lkey, 86400)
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
  'leaseUntil', tostring(lease_until),
  'kind', 'LINE',
  'lineNo', tostring(new_line),
  'softCap', tostring(soft),
  'hardCap', tostring(hard),
  'emptyCloseDelay', tostring(empty_delay),
  'minLines', tostring(min_lines))
redis.call('EXPIRE', ikey, 86400)
redis.call('ZADD', lines_key, new_line, tostring(id))
redis.call('EXPIRE', lines_key, 86400)
redis.call('SADD', occ_key(id), player)
redis.call('EXPIRE', occ_key(id), 86400)
save_pres(id)
local L = {tostring(id), realm, tpl, chosen, '1', '1', 'READY', tostring(now),
           tostring(lease_until), 'LINE', new_line, soft, hard}
local R = pack(L, 1, '0')
cache_op(R)
return R
