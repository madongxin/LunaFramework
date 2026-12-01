
local pend = KEYS[1]
local opid = ARGV[1]
local cand = ARGV[2]
local rawp = redis.call('HGETALL', pend)
if #rawp == 0 then return {'1', 'NOOP'} end
local p = {}
for i = 1, #rawp, 2 do p[rawp[i]] = rawp[i + 1] end
if (p['operationId'] or '') ~= opid then return {'0', 'OP_MISMATCH'} end
if cand ~= '' and (p['candidateToken'] or '') ~= cand then return {'0', 'FENCE_MISMATCH'} end
redis.call('DEL', pend)
return {'1', 'OK'}
