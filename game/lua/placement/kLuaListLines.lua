
local lines_key = KEYS[1]
local prefix = ARGV[1]
local now = tonumber(ARGV[2]) or 0
local hard = tonumber(ARGV[3]) or 0
local ids = redis.call('ZRANGE', lines_key, 0, -1)
local out = {}
for _, id in ipairs(ids) do
  local key = prefix .. 'map:inst:' .. tostring(id)
  local raw = redis.call('HGETALL', key)
  if #raw > 0 then
    local f = {}
    for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
    local stored = tonumber(f['hardCap'] or '0') or 0
    if hard > 0 and stored > hard then
      redis.call('HSET', key, 'hardCap', tostring(hard))
      f['hardCap'] = tostring(hard)
    end
    local occ = tonumber(redis.call('SCARD', prefix .. 'map:occ:' .. tostring(id))) or 0
    out[#out + 1] = tostring(id)
    out[#out + 1] = f['lineNo'] or '0'
    out[#out + 1] = tostring(occ)
    out[#out + 1] = f['softCap'] or '0'
    out[#out + 1] = f['hardCap'] or '0'
    out[#out + 1] = f['state'] or 'CLOSED'
    out[#out + 1] = f['ownerLogicServerId'] or ''
  end
end
return out
