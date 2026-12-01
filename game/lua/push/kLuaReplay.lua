
local list_key = KEYS[1]
local seq_key = KEYS[2]
local last = tonumber(ARGV[1]) or 0
local cur = tonumber(redis.call('GET', seq_key) or '0') or 0
local entries = redis.call('LRANGE', list_key, 0, -1)
local expected = last + 1
local out = {'1', 'OK'}
for _, v in ipairs(entries) do
  local seq = tonumber(string.match(v, '^(%d+)'))
  if seq then
    if seq <= last then
      -- skip already acked
    elseif seq == expected then
      out[#out + 1] = v
      expected = expected + 1
    elseif seq > expected then
      return {'0', 'NEED_SNAPSHOT'}
    end
  end
end
-- 尾部已 Reserve 但未写入 / 空洞：cur 仍领先 expected
if cur >= expected then
  return {'0', 'NEED_SNAPSHOT'}
end
return out
