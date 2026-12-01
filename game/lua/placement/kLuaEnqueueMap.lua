
local prefix = ARGV[1]
local realm = ARGV[2]
local tpl = ARGV[3]
local player = ARGV[4]
local line = tonumber(ARGV[5]) or 0
local token = ARGV[6] or ''
local now = tonumber(ARGV[7]) or 0
local hard = tonumber(ARGV[8]) or 400
if line < 1 then return {'0', 'ERR_INVALID_ARGUMENT', 'line_no required'} end
if hard < 1 then hard = 1 end

local qkey = prefix .. 'map:queue:' .. realm .. ':' .. tpl .. ':' .. tostring(line)
local pkey = prefix .. 'map:qplayer:' .. player
local lkey = prefix .. 'map:line:' .. realm .. ':' .. tpl .. ':' .. tostring(line)

local function rank_of()
  local r = redis.call('ZRANK', qkey, player)
  if r == false then return nil end
  return tonumber(r)
end

local function ready_of(pos)
  local id = redis.call('GET', lkey)
  if not id or id == '' then return 0 end
  local n = tonumber(redis.call('SCARD', prefix .. 'map:occ:' .. id)) or 0
  if pos == 1 and n < hard then return 1 end
  return 0
end

if token ~= '' then
  local tkey = prefix .. 'map:qtok:' .. token
  local raw = redis.call('HGETALL', tkey)
  if #raw == 0 then return {'0', 'ERR_QUEUE_INVALID', 'queue token invalid'} end
  local f = {}
  for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
  if (f['player'] or '') ~= player then
    return {'0', 'ERR_QUEUE_INVALID', 'queue token player mismatch'}
  end
  local rk = rank_of()
  if rk == nil then return {'0', 'ERR_QUEUE_INVALID', 'not in queue'} end
  local pos = rk + 1
  local len = tonumber(redis.call('ZCARD', qkey)) or 0
  return {'1', 'OK', token, tostring(pos), tostring(len), tostring(line),
          tostring(ready_of(pos))}
end

local existing = redis.call('GET', pkey)
if existing and existing ~= '' then
  token = existing
  local rk = rank_of()
  if rk ~= nil then
    local pos = rk + 1
    local len = tonumber(redis.call('ZCARD', qkey)) or 0
    return {'1', 'OK', token, tostring(pos), tostring(len), tostring(line),
            tostring(ready_of(pos))}
  end
end

token = player .. '-' .. realm .. '-' .. tpl .. '-' .. tostring(line) .. '-' .. tostring(now)
redis.call('ZADD', qkey, now, player)
redis.call('EXPIRE', qkey, 3600)
local tkey = prefix .. 'map:qtok:' .. token
redis.call('HMSET', tkey, 'player', player, 'realmId', realm, 'mapTemplateId', tpl,
           'lineNo', tostring(line), 'issuedAt', tostring(now))
redis.call('EXPIRE', tkey, 3600)
redis.call('SET', pkey, token, 'EX', 3600)
local rk = rank_of() or 0
local pos = rk + 1
local len = tonumber(redis.call('ZCARD', qkey)) or 0
return {'1', 'OK', token, tostring(pos), tostring(len), tostring(line),
        tostring(ready_of(pos))}
