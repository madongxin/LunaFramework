
local setkey = KEYS[1]
local prefix = ARGV[1]
local lim = tonumber(ARGV[2]) or 64
local cursor = ARGV[3] or '0'
local page = redis.call('SSCAN', setkey, cursor, 'COUNT', lim)
local nextc = page[1]
local members = page[2]
local expired = {}
local claims = {}
local inspected = 0
for _, pid in ipairs(members) do
  inspected = inspected + 1
  if inspected > lim then break end
  local skey = prefix .. 'session:' .. pid
  local st = redis.call('HGET', skey, 'state')
  if not st then
    redis.call('SREM', setkey, pid)
    redis.call('ZREM', prefix .. 'session:grace', pid)
    expired[#expired + 1] = pid
  elseif st ~= 'ONLINE' then
    redis.call('SREM', setkey, pid)
  else
    local gw = redis.call('HGET', skey, 'gatewayId') or ''
    if gw ~= '' then
      local alive = claims[gw]
      if alive == nil then
        alive = redis.call('EXISTS', prefix .. 'gw_claim:' .. gw)
        claims[gw] = alive
      end
      if alive == 0 then
        redis.call('DEL', skey)
        redis.call('SREM', setkey, pid)
        redis.call('ZREM', prefix .. 'session:grace', pid)
        expired[#expired + 1] = pid
      end
    end
  end
end
local out = {tostring(nextc)}
for _, pid in ipairs(expired) do out[#out + 1] = pid end
return out
