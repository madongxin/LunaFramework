
local key = KEYS[1]
local ttl = tonumber(ARGV[1]) or 120
local v = redis.call('GET', key)
if v then
  if string.sub(v, 1, 5) == 'DONE|' then return {'DONE', v} end
  if v == 'PENDING' then return {'PENDING'} end
end
if redis.call('SET', key, 'PENDING', 'NX', 'EX', ttl) then
  return {'EXECUTE'}
end
v = redis.call('GET', key)
if v and string.sub(v, 1, 5) == 'DONE|' then return {'DONE', v} end
return {'PENDING'}
