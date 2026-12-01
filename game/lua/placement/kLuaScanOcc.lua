
local cursor = ARGV[1]
local match = ARGV[2]
local cnt = tonumber(ARGV[3]) or 16
local r = redis.call('SCAN', cursor, 'MATCH', match, 'COUNT', cnt)
local nextc = r[1]
local keys = r[2]
local out = {tostring(nextc)}
for _, k in ipairs(keys) do
  out[#out + 1] = k
end
return out
