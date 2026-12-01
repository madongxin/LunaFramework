
local cursor = '0'
local match = ARGV[1]
local lim = tonumber(ARGV[2]) or 64
local total = 0
local nkeys = 0
repeat
  local r = redis.call('SCAN', cursor, 'MATCH', match, 'COUNT', 16)
  cursor = r[1]
  for _, k in ipairs(r[2]) do
    total = total + (tonumber(redis.call('SCARD', k)) or 0)
    nkeys = nkeys + 1
    if nkeys >= lim then return {tostring(total)} end
  end
until cursor == '0'
return {tostring(total)}
