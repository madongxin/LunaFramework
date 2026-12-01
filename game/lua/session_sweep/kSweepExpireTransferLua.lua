
local zkey = KEYS[1]
local prefix = ARGV[1]
local now = tonumber(ARGV[2]) or 0
local lim = tonumber(ARGV[3]) or 100
local ids = redis.call('ZRANGEBYSCORE', zkey, '-inf', now, 'LIMIT', 0, lim)
local n = 0
for _, pid in ipairs(ids) do
  local key = prefix .. 'session:' .. pid
  local st = redis.call('HGET', key, 'routeState') or ''
  local dl = tonumber(redis.call('HGET', key, 'transferDeadline') or '0') or 0
  if st == 'TRANSFERRING' and dl > 0 and now >= dl then
    redis.call('HSET', key, 'routeState', 'ONLINE')
    redis.call('HDEL', key, 'transferId', 'transferToLogic', 'transferMapId', 'transferEpoch',
      'transferDeadline')
    n = n + 1
  end
  redis.call('ZREM', zkey, pid)
end
return {tostring(n)}
