
local sess = KEYS[1]
local pend = KEYS[2]
local sid = ARGV[1]
local opid = ARGV[2]
local cand = ARGV[3]
local cand_gen = ARGV[4]
local ttl = tonumber(ARGV[5]) or 7200
local gw = ARGV[6]
local conn = ARGV[7]
local rawp = redis.call('HGETALL', pend)
if #rawp == 0 then return {'0', 'NO_PENDING', 'pending reconnect not found'} end
local p = {}
for i = 1, #rawp, 2 do p[rawp[i]] = rawp[i + 1] end
if (p['operationId'] or '') ~= opid then return {'0', 'OP_MISMATCH', 'operation_id mismatch'} end
if (p['sessionId'] or '') ~= sid then return {'0', 'SID_MISMATCH', 'session_id mismatch'} end
if (p['candidateToken'] or '') ~= cand then return {'0', 'FENCE_MISMATCH', 'candidate fence mismatch'} end
if (p['candidateGeneration'] or '') ~= cand_gen then return {'0', 'GEN_MISMATCH', 'candidate generation mismatch'} end
local raw = redis.call('HGETALL', sess)
if #raw == 0 then return {'0', 'NOT_FOUND', 'session not found'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['sessionId'] or '') ~= sid then return {'0', 'SID_MISMATCH', 'session changed'} end
if (f['token'] or '') ~= (p['oldToken'] or '') then return {'0', 'STALE', 'old fence changed'} end
if (f['generation'] or '') ~= (p['oldGeneration'] or '') then return {'0', 'STALE', 'old generation changed'} end
local state = f['state'] or ''
if state ~= 'DISCONNECTED' and state ~= 'ONLINE' then
  return {'0', 'BAD_STATE', 'session not reconnectable'}
end
local rv = (tonumber(f['routeVersion'] or '0') or 0) + 1
redis.call('HMSET', sess,
  'token', cand,
  'generation', cand_gen,
  'state', 'ONLINE',
  'disconnectDeadline', '0',
  'connectionId', conn,
  'gatewayId', gw,
  'routeVersion', tostring(rv))
redis.call('EXPIRE', sess, ttl)
redis.call('DEL', pend)
return {'1', 'OK', cand, sid, cand_gen, p['logic'] or '', p['mapInstanceId'] or '0',
        p['mapOwnerEpoch'] or '0', tostring(rv),
        f['gatewayId'] or '', f['generation'] or '0', f['sessionId'] or '', f['connectionId'] or '0'}
