
local idle_key = KEYS[1]
local prefix = ARGV[1]
local now = tonumber(ARGV[2]) or 0
local limit = tonumber(ARGV[3]) or 32
if limit < 1 then limit = 1 end
local rows = redis.call('ZRANGE', idle_key, 0, -1, 'WITHSCORES')
local closed = {}
local n = 0
for i = 1, #rows, 2 do
  if n >= limit then break end
  local id = rows[i]
  local last = tonumber(rows[i + 1]) or 0
  local ikey = prefix .. 'map:inst:' .. tostring(id)
  local raw = redis.call('HGETALL', ikey)
  if #raw == 0 then
    redis.call('ZREM', idle_key, id)
  else
    local f = {}
    for j = 1, #raw, 2 do f[raw[j]] = raw[j + 1] end
    local kind = f['kind'] or ''
    local delay = tonumber(f['emptyCloseDelay'] or '0') or 0
    if delay < 1 then
      if kind == 'DUNGEON' then delay = 30 else delay = 300 end
    end
    local occ = tonumber(redis.call('SCARD', prefix .. 'map:occ:' .. tostring(id))) or 0
    if occ > 0 then
      redis.call('ZREM', idle_key, id)
    elseif (f['state'] or '') == 'CLOSED' then
      redis.call('ZREM', idle_key, id)
    else
      local can_close = true
      local skip_delay = false
      if kind == 'LINE' then
        local min_lines = tonumber(f['minLines'] or '1') or 1
        local realm = f['realmId'] or '0'
        local tpl = f['mapTemplateId'] or '0'
        local lines_key = prefix .. 'map:lines:' .. realm .. ':' .. tpl
        local ids = redis.call('ZRANGE', lines_key, 0, -1)
        local live = 0
        local total_occ = 0
        local lowest_ready = 0
        for _, lid in ipairs(ids) do
          local st = redis.call('HGET', prefix .. 'map:inst:' .. tostring(lid), 'state')
          if st == 'READY' then
            live = live + 1
            local rln = tonumber(redis.call('HGET', prefix .. 'map:inst:' .. tostring(lid), 'lineNo') or '0') or 0
            if rln > 0 and (lowest_ready == 0 or rln < lowest_ready) then lowest_ready = rln end
          end
          total_occ = total_occ + (tonumber(redis.call('SCARD', prefix .. 'map:occ:' .. tostring(lid))) or 0)
        end
        local ln = tonumber(f['lineNo'] or '0') or 0
        if live <= min_lines then
          -- 只留 1 线做暖线；空着的 2/3 线关掉，避免一个人出现在二线
          if ln <= 1 or total_occ > 0 then can_close = false end
        elseif ln > 0 and lowest_ready > 0 and ln == lowest_ready then
          can_close = false
        end
        if total_occ == 0 then skip_delay = true end
      end
      if can_close and (skip_delay or now - last >= delay) and (kind == 'LINE' or kind == 'DUNGEON') then
        redis.call('HSET', ikey, 'state', 'CLOSED', 'updatedAt', tostring(now))
        if kind == 'LINE' then
          local realm = f['realmId'] or '0'
          local tpl = f['mapTemplateId'] or '0'
          local ln = f['lineNo'] or '0'
          local lk = prefix .. 'map:line:' .. realm .. ':' .. tpl .. ':' .. ln
          local cur = redis.call('GET', lk)
          if cur == id then redis.call('DEL', lk) end
          redis.call('ZREM', prefix .. 'map:lines:' .. realm .. ':' .. tpl, id)
        end
        redis.call('DEL', prefix .. 'map:members:' .. tostring(id))
        if kind == 'DUNGEON' then
          local realm = f['realmId'] or '0'
          local tpl = f['mapTemplateId'] or '0'
          redis.call('ZREM', prefix .. 'map:dungeons:' .. realm .. ':' .. tpl, id)
        end
        redis.call('ZREM', idle_key, id)
        closed[#closed + 1] = tostring(id)
        n = n + 1
      end
    end
  end
end
return closed
