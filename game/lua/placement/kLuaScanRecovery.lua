
local cursor = ARGV[1]
local match = ARGV[2]
local cnt = tonumber(ARGV[3]) or 32
local now = tonumber(ARGV[4])
local r = redis.call('SCAN', cursor, 'MATCH', match, 'COUNT', cnt)
local nextc = r[1]
local keys = r[2]
local out = {nextc}
for _, k in ipairs(keys) do
  local state = redis.call('HGET', k, 'state') or ''
  local lease_until = tonumber(redis.call('HGET', k, 'leaseUntil') or '0') or 0
  local mid = redis.call('HGET', k, 'mapInstanceId') or string.match(k, '(%d+)$') or '0'
  if state == 'READY' and lease_until > 0 and lease_until <= now then
    out[#out + 1] = 'E:' .. mid
  elseif state == 'RECOVERING' then
    out[#out + 1] = 'R:' .. mid
  end
end
return out
