
local r = redis.call('SET', KEYS[1], ARGV[1], 'NX', 'EX', tonumber(ARGV[2]))
if r then return {'1'} end
return {'0'}
