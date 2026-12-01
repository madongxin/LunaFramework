
local cursor = ARGV[1]
local match = ARGV[2]
local cnt = tonumber(ARGV[3]) or 32
local r = redis.call('SCAN', cursor, 'MATCH', match, 'COUNT', cnt)
local nextc = r[1]
local keys = r[2]
local out = {tostring(nextc)}
for _, k in ipairs(keys) do
  local pid = string.match(k, '(%d+)$')
  if pid then out[#out + 1] = pid end
end
return out
