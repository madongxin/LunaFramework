
local idgen_key = KEYS[1]
local op_key = KEYS[2]
local prefix = ARGV[1]
local realm = ARGV[2]
local tpl = ARGV[3]
local leader = ARGV[4]
local op = ARGV[5]
local members_csv = ARGV[6] or ''
local owner = ARGV[7]
local now = tonumber(ARGV[8])
local lease = tonumber(ARGV[9])
local healthy_csv = ARGV[10] or ''
local soft = tonumber(ARGV[11]) or 5
local hard = tonumber(ARGV[12]) or 5
local empty_delay = tonumber(ARGV[13]) or 30
if soft < 1 then soft = 1 end
if hard < soft then hard = soft end
if empty_delay < 1 then empty_delay = 30 end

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

local function pack(L, occ, idem)
  return {'1', 'OK', L[1], L[2], L[3], L[4], L[5], L[6], L[7], L[8], L[9],
          tostring(occ or 0), idem or '0', 'DUNGEON', '0',
          tostring(soft), tostring(hard)}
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

local seen = {}
local members = {}
if leader ~= '' and leader ~= '0' then
  members[#members + 1] = leader
  seen[leader] = true
end
for token in string.gmatch(members_csv, '[^,]+') do
  if token ~= '' and token ~= '0' and not seen[token] then
    members[#members + 1] = token
    seen[token] = true
  end
end
if #members == 0 then
  return {'0', 'INVALID_ARG', 'leader required'}
end
if #members > hard then
  return {'0', 'ERR_DUNGEON_CREATE_FORBIDDEN', 'too many members'}
end

local id = redis.call('INCR', idgen_key)
local chosen = pick_new_owner(id)
local ikey = prefix .. 'map:inst:' .. tostring(id)
local mkey = prefix .. 'map:members:' .. tostring(id)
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
  'kind', 'DUNGEON',
  'lineNo', '0',
  'softCap', tostring(soft),
  'hardCap', tostring(hard),
  'emptyCloseDelay', tostring(empty_delay),
  'lastOccupiedAt', tostring(now))
redis.call('EXPIRE', ikey, 86400)
for _, pid in ipairs(members) do
  redis.call('SADD', mkey, pid)
end
redis.call('EXPIRE', mkey, 86400)
redis.call('ZADD', prefix .. 'map:idle', now, tostring(id))
redis.call('ZADD', prefix .. 'map:dungeons:' .. realm .. ':' .. tpl, now, tostring(id))
local L = {tostring(id), realm, tpl, chosen, '1', '1', 'READY', tostring(now),
           tostring(lease_until)}
local R = pack(L, 0, '0')
cache_op(R)
return R
