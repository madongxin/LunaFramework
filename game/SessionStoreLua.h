#pragma once

/**
 * @file SessionStoreLua.h
 * @brief 原 cpp 匿名命名空间中的 Lua 脚本，文本原样搬出。
 */

namespace session_store_lua {

// ---------------------------------------------------------------------------
// Redis Lua：会话写路径必须走脚本（CAS generation / fence / state）
// AcquireSession：原子踢号/建会话/递增 generation
// ---------------------------------------------------------------------------
constexpr char kLuaAcquire[] = R"LUA(
local key = KEYS[1]
local kick = tonumber(ARGV[1])
local device = ARGV[2]
local token = ARGV[3]
local session_id = ARGV[4]
local server_id = ARGV[5]
local login_time = ARGV[6]
local gateway_id = ARGV[7]
local logic_id = ARGV[8]
local map_id = ARGV[9]
local map_epoch = ARGV[10]
local route_version = ARGV[11]
local ttl = tonumber(ARGV[12])
local now = tonumber(ARGV[13])
local raw = redis.call('HGETALL', key)
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
local state = f['state']
local deadline = tonumber(f['disconnectDeadline'] or '0') or 0
if state == 'DISCONNECTED' and deadline > 0 and now > deadline then
  redis.call('DEL', key)
  f = {}
  state = nil
end
local old_gen = tonumber(f['generation'] or '0') or 0
local old_gw = f['gatewayId'] or ''
local old_sid = f['sessionId'] or ''
local old_token = f['token'] or ''
local old_device = f['deviceId'] or ''
local old_logic = f['gamelogicInstanceId'] or ''
local old_map = f['mapInstanceId'] or '0'
local old_epoch = f['mapOwnerEpoch'] or '0'
local old_rv = f['routeVersion'] or '0'
local old_server = f['serverId'] or '0'
local old_login = f['loginTime'] or '0'
local kicked = 0
if state ~= nil then
  kicked = 1
  if state == 'ONLINE' and kick == 0 and (f['deviceId'] or '') ~= device then
    return {'0', 'ALREADY_ONLINE', 'already logged in on another device'}
  end
end
local gen = 1
if old_gen > 0 then gen = old_gen + 1 end
redis.call('HMSET', key,
  'token', token,
  'sessionId', session_id,
  'serverId', server_id,
  'loginTime', login_time,
  'deviceId', device,
  'state', 'ONLINE',
  'gatewayId', gateway_id,
  'connectionId', '0',
  'generation', tostring(gen),
  'disconnectDeadline', '0',
  'gamelogicInstanceId', logic_id,
  'mapInstanceId', map_id,
  'mapOwnerEpoch', map_epoch,
  'routeVersion', route_version)
redis.call('EXPIRE', key, ttl)
return {'1', 'OK', tostring(gen), route_version, tostring(kicked), token, session_id, logic_id, map_id, map_epoch,
        old_gw, old_sid, tostring(old_gen), old_token, old_device, old_logic, old_map, old_epoch, old_rv,
        old_server, old_login}
)LUA";

// 幂等操作：PENDING / DONE|payload；同 operation_id 超时重试返回同一结果
constexpr char kLuaOpBegin[] = R"LUA(
local key = KEYS[1]
local ttl = tonumber(ARGV[1]) or 120
local v = redis.call('GET', key)
if v then
  if string.sub(v, 1, 5) == 'DONE|' then return {'DONE', v} end
  if v == 'PENDING' then return {'PENDING'} end
end
if redis.call('SET', key, 'PENDING', 'NX', 'EX', ttl) then
  return {'EXECUTE'}
end
v = redis.call('GET', key)
if v and string.sub(v, 1, 5) == 'DONE|' then return {'DONE', v} end
return {'PENDING'}
)LUA";

constexpr char kLuaOpComplete[] = R"LUA(
local key = KEYS[1]
local payload = ARGV[1]
local ttl = tonumber(ARGV[2]) or 86400
redis.call('SET', key, payload, 'EX', ttl)
return {'1'}
)LUA";

constexpr char kLuaOpAbort[] = R"LUA(
local key = KEYS[1]
if redis.call('GET', key) == 'PENDING' then
  redis.call('DEL', key)
end
return {'1'}
)LUA";

constexpr char kLuaRestorePrevious[] = R"LUA(
local key = KEYS[1]
local expect_new = ARGV[1]
local old_token = ARGV[2]
local old_sid = ARGV[3]
local old_gen = ARGV[4]
local old_gw = ARGV[5]
local old_device = ARGV[6]
local old_logic = ARGV[7]
local old_map = ARGV[8]
local old_epoch = ARGV[9]
local old_rv = ARGV[10]
local old_server = ARGV[11]
local old_login = ARGV[12]
local ttl = tonumber(ARGV[13]) or 7200
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['token'] or '') ~= expect_new then
  return {'0', 'NOT_OWNER'}
end
if old_token == '' or old_sid == '' then
  redis.call('DEL', key)
  return {'1', 'DELETED'}
end
redis.call('HMSET', key,
  'token', old_token,
  'sessionId', old_sid,
  'generation', old_gen,
  'gatewayId', old_gw,
  'deviceId', old_device,
  'gamelogicInstanceId', old_logic,
  'mapInstanceId', old_map,
  'mapOwnerEpoch', old_epoch,
  'routeVersion', old_rv,
  'serverId', old_server,
  'loginTime', old_login,
  'state', 'ONLINE',
  'connectionId', '0',
  'disconnectDeadline', '0')
redis.call('EXPIRE', key, ttl)
return {'1', 'RESTORED'}
)LUA";

constexpr char kLuaOpInvalidate[] = R"LUA(
local key = KEYS[1]
redis.call('DEL', key)
return {'1'}
)LUA";

constexpr char kLuaReconnect[] = R"LUA(
local key = KEYS[1]
local sid = ARGV[1]
local ticket = ARGV[2]
local new_token = ARGV[3]
local ttl = tonumber(ARGV[4])
local now = tonumber(ARGV[5])
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND', 'session not found'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
local state = f['state'] or 'ONLINE'
local deadline = tonumber(f['disconnectDeadline'] or '0') or 0
if state == 'DISCONNECTED' and deadline > 0 and now > deadline then
  redis.call('DEL', key)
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
local rv = (tonumber(f['routeVersion'] or '0') or 0) + 1
redis.call('HMSET', key,
  'token', new_token,
  'generation', tostring(gen),
  'state', 'ONLINE',
  'disconnectDeadline', '0',
  'connectionId', '0',
  'gatewayId', '',
  'routeVersion', tostring(rv))
redis.call('EXPIRE', key, ttl)
return {'1', 'OK', new_token, f['sessionId'] or '', tostring(gen),
        f['gamelogicInstanceId'] or '', f['mapInstanceId'] or '0',
        f['mapOwnerEpoch'] or '0', tostring(rv)}
)LUA";

constexpr char kLuaPrepareReconnect[] = R"LUA(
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
)LUA";

constexpr char kLuaCommitReconnect[] = R"LUA(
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
)LUA";

constexpr char kLuaAbortReconnect[] = R"LUA(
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
)LUA";

constexpr char kLuaMarkDisconnected[] = R"LUA(
local key = KEYS[1]
local online = KEYS[2]
local grace_z = KEYS[3]
local pres = KEYS[4]
local token = ARGV[1]
local gen = ARGV[2]
local grace = tonumber(ARGV[3])
local now = tonumber(ARGV[4])
local ttl = tonumber(ARGV[5])
local player = ARGV[6]
local prefix = ARGV[7]
local function park_occ()
  if pres == nil or pres == '' or player == nil or player == '' then return end
  local rawp = redis.call('HGETALL', pres)
  if #rawp == 0 then return end
  local pf = {}
  for i = 1, #rawp, 2 do pf[rawp[i]] = rawp[i + 1] end
  if (pf['state'] or '') == 'parked' then return end
  local inst = pf['mapInstanceId'] or '0'
  if inst ~= '0' and inst ~= '' then
    redis.call('SREM', prefix .. 'map:occ:' .. inst, player)
    local n = tonumber(redis.call('SCARD', prefix .. 'map:occ:' .. inst)) or 0
    if n == 0 then
      redis.call('HSET', prefix .. 'map:inst:' .. inst, 'lastOccupiedAt', tostring(now))
      redis.call('ZADD', prefix .. 'map:idle', now, inst)
    end
  end
  redis.call('HSET', pres, 'state', 'parked', 'parkedAt', tostring(now))
end
local raw = redis.call('HGETALL', key)
if #raw == 0 then
  if online ~= nil and online ~= '' and player ~= '' then redis.call('SREM', online, player) end
  return {'0', 'NOT_FOUND'}
end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['token'] or '') ~= token or (f['generation'] or '') ~= gen then
  return {'0', 'STALE'}
end
local state = f['state'] or 'ONLINE'
if state ~= 'ONLINE' then
  if online ~= nil and online ~= '' and player ~= '' then redis.call('SREM', online, player) end
  return {'1', 'NOOP'}
end
local deadline = now + grace
redis.call('HMSET', key,
  'state', 'DISCONNECTED',
  'disconnectDeadline', tostring(deadline),
  'connectionId', '0')
redis.call('EXPIRE', key, ttl)
if online ~= nil and online ~= '' and player ~= '' then redis.call('SREM', online, player) end
if grace_z ~= nil and grace_z ~= '' and player ~= '' then redis.call('ZADD', grace_z, deadline, player) end
park_occ()
return {'1', 'OK', tostring(deadline)}
)LUA";

constexpr char kLuaKick[] = R"LUA(
local key = KEYS[1]
local new_token = ARGV[1]
local ttl = tonumber(ARGV[2]) or 7200
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND', 'session not found'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
local gen = (tonumber(f['generation'] or '0') or 0) + 1
redis.call('HMSET', key,
  'token', new_token,
  'generation', tostring(gen),
  'connectionId', '0')
redis.call('EXPIRE', key, ttl)
return {'1', 'OK', tostring(gen), f['gatewayId'] or '', f['token'] or '', f['sessionId'] or '',
        tostring((tonumber(f['generation'] or '0') or 0))}
)LUA";

constexpr char kLuaLogout[] = R"LUA(
local key = KEYS[1]
local token = ARGV[1]
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'1', 'ALREADY_OFFLINE'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if token ~= '' and (f['token'] or '') ~= token then
  return {'0', 'TOKEN_MISMATCH', 'token mismatch'}
end
redis.call('DEL', key)
return {'1', 'OK'}
)LUA";

constexpr char kLuaUpdatePlayerRoute[] = R"LUA(
local key = KEYS[1]
local token = ARGV[1]
local logic = ARGV[2]
local map_id = ARGV[3]
local epoch = ARGV[4]
local want_rv = ARGV[5]
local gateway = ARGV[6]
local push = ARGV[7]
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND', 'session not found'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['token'] or '') ~= token then
  return {'0', 'TOKEN_MISMATCH', 'fence mismatch'}
end
local cur = tonumber(f['routeVersion'] or '0') or 0
local new_rv = tonumber(want_rv) or 0
if new_rv == 0 then new_rv = cur + 1 end
if new_rv < cur then
  return {'0', 'STALE_ROUTE', 'route_version stale'}
end
redis.call('HMSET', key,
  'gamelogicInstanceId', logic,
  'mapInstanceId', map_id,
  'mapOwnerEpoch', epoch,
  'routeVersion', tostring(new_rv))
if gateway ~= '' then redis.call('HSET', key, 'gatewayId', gateway) end
if push ~= '' then redis.call('HSET', key, 'pushEndpoint', push) end
return {'1', 'OK', tostring(new_rv)}
)LUA";

constexpr char kLuaBeginPlayerTransfer[] = R"LUA(
local key = KEYS[1]
local token = ARGV[1]
local expect_rv = tonumber(ARGV[2]) or 0
local from_logic = ARGV[3]
local to_logic = ARGV[4]
local map_id = ARGV[5]
local epoch = ARGV[6]
local tid = ARGV[7]
local gateway = ARGV[8]
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND', 'session not found'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['token'] or '') ~= token then
  return {'0', 'TOKEN_MISMATCH', 'fence mismatch'}
end
if (f['state'] or '') ~= 'ONLINE' and (f['state'] or '') ~= 'TRANSFERRING' then
  return {'0', 'BAD_STATE', 'session not ONLINE'}
end
local cur = tonumber(f['routeVersion'] or '0') or 0
if expect_rv ~= 0 and expect_rv ~= cur then
  return {'0', 'STALE_ROUTE', 'route_version mismatch', tostring(cur)}
end
if (f['routeState'] or '') == 'TRANSFERRING' then
  if tid ~= '' and (f['transferId'] or '') == tid then
    return {'1', 'IDEMPOTENT', tid, tostring(cur), 'TRANSFERRING'}
  end
  return {'0', 'IN_TRANSFER', 'already transferring', f['transferId'] or ''}
end
if from_logic ~= '' and (f['gamelogicInstanceId'] or '') ~= '' and
   (f['gamelogicInstanceId'] or '') ~= from_logic then
  return {'0', 'FROM_MISMATCH', 'from logic mismatch'}
end
if tid == '' then tid = to_logic .. ':' .. map_id .. ':' .. tostring(cur + 1) end
local now = tonumber(ARGV[9]) or 0
local ttl = tonumber(ARGV[10]) or 30
local dl = now + ttl
redis.call('HMSET', key,
  'routeState', 'TRANSFERRING',
  'transferId', tid,
  'transferToLogic', to_logic,
  'transferMapId', map_id,
  'transferEpoch', epoch,
  'transferDeadline', tostring(dl))
if gateway ~= '' then redis.call('HSET', key, 'gatewayId', gateway) end
if KEYS[2] ~= nil and KEYS[2] ~= '' then
  redis.call('ZADD', KEYS[2], dl, ARGV[11])
end
return {'1', 'OK', tid, tostring(cur), 'TRANSFERRING'}
)LUA";

constexpr char kLuaCommitPlayerTransfer[] = R"LUA(
local key = KEYS[1]
local token = ARGV[1]
local tid = ARGV[2]
local to_logic = ARGV[3]
local map_id = ARGV[4]
local epoch = ARGV[5]
local gateway = ARGV[6]
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND', 'session not found'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['token'] or '') ~= token then
  return {'0', 'TOKEN_MISMATCH', 'fence mismatch'}
end
if (f['routeState'] or '') ~= 'TRANSFERRING' then
  -- 幂等：已提交且目标一致
  if (f['gamelogicInstanceId'] or '') == to_logic and (f['mapInstanceId'] or '') == map_id then
    return {'1', 'IDEMPOTENT', tostring(f['routeVersion'] or '0'), to_logic, map_id, epoch, 'ONLINE'}
  end
  return {'0', 'NOT_TRANSFERRING', 'not in TRANSFERRING'}
end
if (f['transferId'] or '') ~= tid then
  return {'0', 'TRANSFER_MISMATCH', 'transfer_id mismatch'}
end
local cur = tonumber(f['routeVersion'] or '0') or 0
local new_rv = cur + 1
redis.call('HMSET', key,
  'gamelogicInstanceId', to_logic,
  'mapInstanceId', map_id,
  'mapOwnerEpoch', epoch,
  'routeVersion', tostring(new_rv),
  'routeState', 'ONLINE')
redis.call('HDEL', key, 'transferId', 'transferToLogic', 'transferMapId', 'transferEpoch',
  'transferDeadline')
if KEYS[2] ~= nil and KEYS[2] ~= '' then redis.call('ZREM', KEYS[2], ARGV[7]) end
if gateway ~= '' then redis.call('HSET', key, 'gatewayId', gateway) end
return {'1', 'OK', tostring(new_rv), to_logic, map_id, epoch, 'ONLINE'}
)LUA";

constexpr char kLuaAbortPlayerTransfer[] = R"LUA(
local key = KEYS[1]
local token = ARGV[1]
local tid = ARGV[2]
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND', 'session not found'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['token'] or '') ~= token then
  return {'0', 'TOKEN_MISMATCH', 'fence mismatch'}
end
if (f['routeState'] or '') ~= 'TRANSFERRING' then
  return {'1', 'IDEMPOTENT', tostring(f['routeVersion'] or '0'), f['routeState'] or 'ONLINE'}
end
if tid ~= '' and (f['transferId'] or '') ~= tid then
  return {'0', 'TRANSFER_MISMATCH', 'transfer_id mismatch'}
end
redis.call('HSET', key, 'routeState', 'ONLINE')
redis.call('HDEL', key, 'transferId', 'transferToLogic', 'transferMapId', 'transferEpoch',
  'transferDeadline')
if KEYS[2] ~= nil and KEYS[2] ~= '' then redis.call('ZREM', KEYS[2], ARGV[3]) end
return {'1', 'OK', tostring(f['routeVersion'] or '0'), 'ONLINE'}
)LUA";

constexpr char kLuaBindConnection[] = R"LUA(
local key = KEYS[1]
local token = ARGV[1]
local gateway_id = ARGV[2]
local connection_id = ARGV[3]
local ttl = tonumber(ARGV[4])
local raw = redis.call('HGETALL', key)
if #raw == 0 then return {'0', 'NOT_FOUND'} end
local f = {}
for i = 1, #raw, 2 do f[raw[i]] = raw[i + 1] end
if (f['token'] or '') ~= token then
  return {'0', 'TOKEN_MISMATCH'}
end
redis.call('HMSET', key,
  'gatewayId', gateway_id,
  'connectionId', connection_id,
  'state', 'ONLINE',
  'disconnectDeadline', '0')
redis.call('EXPIRE', key, ttl)
return {'1', 'OK'}
)LUA";

}  // namespace session_store_lua
