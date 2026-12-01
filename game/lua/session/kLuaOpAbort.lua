
local key = KEYS[1]
if redis.call('GET', key) == 'PENDING' then
  redis.call('DEL', key)
end
return {'1'}
