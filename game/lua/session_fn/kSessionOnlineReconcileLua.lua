
local setkey = KEYS[1]
local prefix = ARGV[1]
local lim = tonumber(ARGV[2]) or 64
local members = redis.call('SRANDMEMBER', setkey, lim)
if type(members) ~= 'table' then return {tostring(redis.call('SCARD', setkey))} end
for _, pid in ipairs(members) do
  local st = redis.call('HGET', prefix .. 'session:' .. pid, 'state')
  if st ~= 'ONLINE' then
    redis.call('SREM', setkey, pid)
  end
end
return {tostring(redis.call('SCARD', setkey))}
