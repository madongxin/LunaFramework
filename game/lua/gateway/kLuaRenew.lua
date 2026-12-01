
local cur = redis.call('GET', KEYS[1])
if cur == false then
  local r = redis.call('SET', KEYS[1], ARGV[1], 'NX', 'EX', tonumber(ARGV[2]))
  if r then return {'1', 'RECLAIMED'} end
  return {'0', 'HELD'}
end
if cur ~= ARGV[1] then return {'0', 'FOREIGN'} end
redis.call('EXPIRE', KEYS[1], tonumber(ARGV[2]))
return {'1', 'RENEWED'}
