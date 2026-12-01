
local key = KEYS[1]
redis.call('DEL', key)
return {'1'}
