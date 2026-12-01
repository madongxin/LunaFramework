
redis.call('LPUSH', KEYS[1], ARGV[1])
redis.call('LTRIM', KEYS[1], 0, 999)
redis.call('EXPIRE', KEYS[1], 604800)
return {'1'}
