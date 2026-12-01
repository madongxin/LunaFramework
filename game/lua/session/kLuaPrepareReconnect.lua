
local sess = KEYS[1]
local pend = KEYS[2]
local sid = ARGV[1]
local ticket = ARGV[2]
local cand = ARGV[3]
local pend_ttl = tonumber(ARGV[4]) or 15
local now = tonumber(ARGV[5]) or 0
local opid = ARGV[6]
local rawp = redis.call('HGETALL', pend)
if #rawp > 0 then
  local p = {}
  for i = 1, #rawp, 2 do p[rawp[i]] = rawp[i + 1] end
  if (p['sessionId'] or '') == sid and (p['oldToken'] or '') == ticket then
    return {'1', 'IDEMPOTENT', p['candidateToken'] or cand, p['candidateGeneration'] or '0',
            p['sessionId'] or sid, p['logic'] or '', p['mapInstanceId'] or '0',
            p['mapOwnerEpoch'] or '0', p['routeVersion'] or '0', p['oldGeneration'] or '0'}
  end
  return {'0', 'OP_CONFLICT', 'pending operation exists'}
end
local raw = redis.call('HGETALL', sess)
if #raw == 0 then return {'0', 'NOT_FOUND', 'session not found'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
local state = f['state'] or 'ONLINE'
local deadline = tonumber(f['disconnectDeadline'] or '0') or 0
if state == 'DISCONNECTED' and deadline > 0 and now > deadline then
  redis.call('DEL', sess)
  return {'0', 'GRACE_EXPIRED', 'reconnect grace expired'}
end
if state ~= 'DISCONNECTED' and state ~= 'ONLINE' then
  return {'0', 'BAD_STATE', 'session not reconnectable'}
end
if (f['sessionId'] or '') ~= sid then
  return {'0', 'SID_MISMATCH', 'session_id mismatch'}
end
if (f['token'] or '') ~= ticket then
  return {'0', 'TICKET_MISMATCH', 'reconnect_ticket mismatch'}
end
local gen = (tonumber(f['generation'] or '0') or 0) + 1
redis.call('HMSET', pend,
  'sessionId', sid,
  'oldToken', ticket,
  'oldGeneration', f['generation'] or '0',
  'candidateToken', cand,
  'candidateGeneration', tostring(gen),
  'logic', f['gamelogicInstanceId'] or '',
  'mapInstanceId', f['mapInstanceId'] or '0',
  'mapOwnerEpoch', f['mapOwnerEpoch'] or '0',
  'routeVersion', f['routeVersion'] or '0',
  'operationId', opid,
  'state', 'PREPARED')
redis.call('EXPIRE', pend, pend_ttl)
return {'1', 'OK', cand, tostring(gen), sid, f['gamelogicInstanceId'] or '',
        f['mapInstanceId'] or '0', f['mapOwnerEpoch'] or '0', f['routeVersion'] or '0',
        f['generation'] or '0'}
