#!/usr/bin/env bash
# 正式一键启动（多开常驻）：
#   2×gateway + 2×gamelogic + 2×gamedb + 1×globalservice + 2×session
# 启动结束后打印客户端可连接的 Gateway 端口。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

ulimit -n 65535 || true
# 苏州 3000 压测：单 IP 连入 + 长连接保活（默认 45s idle 撑不到进完）
export LUNASERVER_CONNECT_RATE_MAX="${LUNASERVER_CONNECT_RATE_MAX:-5000}"
export LUNASERVER_IDLE_TIMEOUT_MS="${LUNASERVER_IDLE_TIMEOUT_MS:-3600000}"
export LUNASERVER_FORMAL="${LUNASERVER_FORMAL:-1}"
# 两个 Gateway 共用一条出口。这里的 Mbps 是整机预算，进程内再按实例数拆开。
export LUNASERVER_EGRESS_BUDGET_MBPS="${LUNASERVER_EGRESS_BUDGET_MBPS:-2.4}"
export LUNASERVER_GATEWAY_INSTANCES="${LUNASERVER_GATEWAY_INSTANCES:-2}"
# P0 enforce + P1 外推：905 验收后正式默认开（可用 =0 关闭）。
export LUNASERVER_EGRESS_ENFORCE="${LUNASERVER_EGRESS_ENFORCE:-1}"
export LUNASERVER_EGRESS_SHARED_CLASS_KBIT="${LUNASERVER_EGRESS_SHARED_CLASS_KBIT:-2600}"
export LUNASERVER_AOI_EXTRAPOLATE="${LUNASERVER_AOI_EXTRAPOLATE:-1}"
# 2026-11-25 压测：出口打满后 MOVE silence p50≈1.5s。开近远层并把近层配额抬到 75%，
# 让有限带宽优先近邻；远层靠 FAR_INTERVAL 降频。可用 =0 回退。
export LUNASERVER_AOI_V2_LAYERS="${LUNASERVER_AOI_V2_LAYERS:-1}"
export LUNASERVER_NEAR_QUOTA_PERCENT="${LUNASERVER_NEAR_QUOTA_PERCENT:-75}"
export LUNASERVER_AOI_V2_FAR_INTERVAL_MS="${LUNASERVER_AOI_V2_FAR_INTERVAL_MS:-1000}"
# move-trace 热路径默认关（显式 1 才开），避免 logic 日志数十 MB 刷盘。
export LUNASERVER_MOVE_TRACE="${LUNASERVER_MOVE_TRACE:-0}"
export LUNASERVER_LOG_JSON="${LUNASERVER_LOG_JSON:-1}"
# 只读提示，避免因磁盘告警阻断启动；不更改历史归档保留策略。
if [[ -d log ]]; then
    python3 scripts/log_capacity.py || echo "WARN: check log capacity and retention" >&2
fi
export LUNASERVER_SESSION_REPLACE_GRACE_SEC="${LUNASERVER_SESSION_REPLACE_GRACE_SEC:-3}"
# 重连风暴：抬高 Login/Reconnect 并发与 reconnect 预留，避免「账在线满却连不回来」。
export LUNASERVER_LOGIN_INFLIGHT_MAX="${LUNASERVER_LOGIN_INFLIGHT_MAX:-512}"
export LUNASERVER_LOGIN_RECONNECT_RESERVE="${LUNASERVER_LOGIN_RECONNECT_RESERVE:-128}"
export LUNASERVER_LOGIN_BIND_INFLIGHT="${LUNASERVER_LOGIN_BIND_INFLIGHT:-512}"
export LUNASERVER_LOGIN_ENTER_INFLIGHT="${LUNASERVER_LOGIN_ENTER_INFLIGHT:-512}"

RUN_DIR="${LUNASERVER_RUN_DIR:-$ROOT/run/formal}"
mkdir -p "$RUN_DIR/logs"
# 公网观察页令牌。文件在 run/formal，不进 git。未设置时回环仍可开，公网 403。
if [[ -z "${LUNASERVER_HTTP_ACCESS_TOKEN:-}" && -f "$RUN_DIR/http_access_token" ]]; then
  LUNASERVER_HTTP_ACCESS_TOKEN="$(tr -d '[:space:]' < "$RUN_DIR/http_access_token")"
  export LUNASERVER_HTTP_ACCESS_TOKEN
fi

# ---- 端口（可用环境变量覆盖）----
# Gateway ×2（★ 客户端连 GAME 口）
HTTP_G0="${LUNASERVER_HTTP_G0:-8080}"
GAME_G0="${LUNASERVER_GAME_G0:-8081}"
HTTP_G1="${LUNASERVER_HTTP_G1:-8082}"
GAME_G1="${LUNASERVER_GAME_G1:-8083}"

# GameLogic ×2
HTTP_L0="${LUNASERVER_HTTP_L0:-8090}"
LOGIC0="${LUNASERVER_LOGIC0:-8201}"
HTTP_L1="${LUNASERVER_HTTP_L1:-8091}"
LOGIC1="${LUNASERVER_LOGIC1:-8202}"

# GlobalService ×1 / Session ×2（Redis 权威；Placement 无状态）
HTTP_W="${LUNASERVER_HTTP_W:-8092}"
WORLD="${LUNASERVER_WORLD:-8301}"
HTTP_S="${LUNASERVER_HTTP_S:-8093}"
SESSION="${LUNASERVER_SESSION:-8401}"
HTTP_S2="${LUNASERVER_HTTP_S2:-8096}"
: "${LUNASERVER_SESSION2:=8402}"
SESSION2="${LUNASERVER_SESSION2}"
PUSH_G0=$((GAME_G0 + 100))
PUSH_G1=$((GAME_G1 + 100))

# GameDB ×2
HTTP_D0="${LUNASERVER_HTTP_D0:-8094}"
GAMEDB0="${LUNASERVER_GAMEDB0:-8501}"
HTTP_D1="${LUNASERVER_HTTP_D1:-8095}"
GAMEDB1="${LUNASERVER_GAMEDB1:-8502}"

pick_bin() {
  local name="$1"
  if [[ -x "$ROOT/build/test/${name}" ]]; then
    echo "$ROOT/build/test/${name}"
  elif [[ -x "$ROOT/build/test/server" ]]; then
    echo "$ROOT/build/test/server"
  else
    echo ""
  fi
}

SESSION_BIN="$(pick_bin session)"
GAMEDB_BIN="$(pick_bin gamedb)"
WORLD_BIN="$(pick_bin globalservice)"
LOGIC_BIN="$(pick_bin gamelogic)"
GW_BIN="$(pick_bin gateway)"

if [[ -z "$GW_BIN" ]]; then
  echo "ERROR: 未找到二进制，请先编译："
  echo "  ./scripts/build.sh Debug"
  exit 1
fi

if [[ -f "$RUN_DIR/pids" ]]; then
  echo "已有正式实例在跑（$RUN_DIR/pids）。请先："
  echo "  ./scripts/stop_formal.sh"
  exit 1
fi

# 防御：上次被 kill -9 / 崩溃停机时 stop 未跑，Redis 仍可能有幽灵 ONLINE/分线。
# 启动前再清一次运行时态（保留 friend/svc）；并清 gw_claim 以便本轮 ClaimOrFail。
if [[ -x "$ROOT/scripts/redis_clear_runtime.sh" ]]; then
  CLEAR_GW_CLAIM=1 "$ROOT/scripts/redis_clear_runtime.sh" || true
fi

# player_profile 等表由 versioned SQL 升级；Formal 运行期不做隐式 DDL
if [[ -f "$ROOT/config/mysql.cnf" ]]; then
  "$ROOT/scripts/migrate_db.sh"
fi

detect_advertise_host() {
  if [[ -n "${LUNASERVER_ADVERTISE_HOST:-}" ]]; then
    echo "$LUNASERVER_ADVERTISE_HOST"
    return
  fi
  local ip=""
  ip="$(curl -fsS -m 1 http://100.100.100.200/latest/meta-data/eip-ipv4 2>/dev/null || true)"
  [[ -z "$ip" ]] && ip="$(curl -fsS -m 1 http://100.100.100.200/latest/meta-data/public-ipv4 2>/dev/null || true)"
  if [[ -z "$ip" ]]; then
    ip="$(hostname -I 2>/dev/null | awk '{print $1}')"
  fi
  echo "${ip:-127.0.0.1}"
}

ADVERTISE_HOST="$(detect_advertise_host)"
export LUNASERVER_ADVERTISE_HOST="${LUNASERVER_ADVERTISE_HOST:-$ADVERTISE_HOST}"

backup_cnf() {
  local f="$1"
  [[ -f "$f" ]] || return 0
  [[ -f "$RUN_DIR/$(basename "$f").bak" ]] || cp -a "$f" "$RUN_DIR/$(basename "$f").bak"
}

GW_CNF="$ROOT/config/gateway.cnf"
WORLD_CNF="$ROOT/config/globalservice.cnf"
SESSION_CNF="$ROOT/config/session.cnf"
GAMEDB_CNF="$ROOT/config/gamedb.cnf"
LOGIC_CNF="$ROOT/config/gamelogic.cnf"

backup_cnf "$GW_CNF"
backup_cnf "$WORLD_CNF"
backup_cnf "$SESSION_CNF"
backup_cnf "$GAMEDB_CNF"
backup_cnf "$LOGIC_CNF"

# 两套 Gateway 共用同一份路由；Logic/GameDB 多地址
printf '%s\n' \
  "logic_addrs=127.0.0.1:${LOGIC0},127.0.0.1:${LOGIC1}" \
  "logic_instance_ids=gl-0,gl-1" \
  "globalservice_addrs=127.0.0.1:${WORLD}" \
  "session_addrs=127.0.0.1:${SESSION}${LUNASERVER_SESSION2:+,127.0.0.1:${LUNASERVER_SESSION2}}" \
  "session_instance_ids=sess-0${LUNASERVER_SESSION2:+,sess-1}" \
  "gamedb_addrs=127.0.0.1:${GAMEDB0},127.0.0.1:${GAMEDB1}" \
  "etcd_endpoints=" \
  "rpc_timeout_ms=3000" \
  "ssl_enable=0" >"$GW_CNF"

printf '%s\n' \
  "listen_addr=0.0.0.0:${WORLD}" \
  "idle_timeout_sec=30" \
  "gamedb_addrs=127.0.0.1:${GAMEDB0},127.0.0.1:${GAMEDB1}" \
  "gateway_push_addrs=gw-0=${LUNASERVER_ADVERTISE_HOST}:${PUSH_G0},gw-1=${LUNASERVER_ADVERTISE_HOST}:${PUSH_G1}" \
  "ssl_enable=0" >"$WORLD_CNF"

printf '%s\n' \
  "listen_addr=0.0.0.0:${SESSION}" \
  "idle_timeout_sec=30" \
  "logic_instance_ids=gl-0,gl-1" \
  "gamedb_addrs=127.0.0.1:${GAMEDB0},127.0.0.1:${GAMEDB1}" \
  "gateway_push_addrs=gw-0=${LUNASERVER_ADVERTISE_HOST}:${PUSH_G0},gw-1=${LUNASERVER_ADVERTISE_HOST}:${PUSH_G1}" \
  "ssl_enable=0" >"$SESSION_CNF"

# gamedb/gamelogic 的 listen 以进程 argv 覆盖为准；cnf 写主实例便于手工启
printf '%s\n' \
  "listen_addr=0.0.0.0:${GAMEDB0}" \
  "idle_timeout_sec=30" \
  "nats_url=" \
  "session_addrs=127.0.0.1:${SESSION}${LUNASERVER_SESSION2:+,127.0.0.1:${LUNASERVER_SESSION2}}" \
  "gateway_push_addrs=gw-0=${LUNASERVER_ADVERTISE_HOST}:${PUSH_G0},gw-1=${LUNASERVER_ADVERTISE_HOST}:${PUSH_G1}" \
  "ssl_enable=0" >"$GAMEDB_CNF"

printf '%s\n' \
  "listen_addr=127.0.0.1:${LOGIC0}" \
  "idle_timeout_sec=30" \
  "instance_id=gl-0" \
  "session_addrs=127.0.0.1:${SESSION}${LUNASERVER_SESSION2:+,127.0.0.1:${LUNASERVER_SESSION2}}" \
  "gamedb_addrs=127.0.0.1:${GAMEDB0},127.0.0.1:${GAMEDB1}" \
  "gateway_push_addrs=gw-0=${LUNASERVER_ADVERTISE_HOST}:${PUSH_G0},gw-1=${LUNASERVER_ADVERTISE_HOST}:${PUSH_G1}" \
  "ssl_enable=0" \
  "map_data_dir=${ROOT}/config/maps" \
  "public_map_capacity=50" \
  "aoi_view_radius_cells=2" \
  "map_tick_hz=10" >"$LOGIC_CNF"

# bin role logfile instance_id rpc_addr http_addr [game_addr] -- argv...
start_proc() {
  local bin="$1" role="$2" logfile="$3" iid="$4" rpc="$5" http="$6" game="${7:--}"
  shift 7
  if [[ "$(basename "$bin")" == "server" ]]; then
    nohup "$bin" "$role" "$@" >"$logfile" 2>&1 &
  else
    nohup "$bin" "$@" >"$logfile" 2>&1 &
  fi
  local pid=$!
  echo "$pid" >>"$RUN_DIR/pids"
  e2e_inv_append "$role" "$iid" "$pid" "$rpc" "$http" "$game"
  echo "  started $role/$iid pid=$pid log=$logfile"
}

: >"$RUN_DIR/pids"
# shellcheck disable=SC1090
source "$ROOT/scripts/e2e_inventory.sh"
export LUNASERVER_RUN_DIR="$RUN_DIR"
e2e_inv_init

wait_ready() {
  local label="$1" file="$2" pattern="$3" http_port="${4:-}" tcp_port="${5:-}" timeout_sec="${6:-40}"
  local waited=0
  while (( waited < timeout_sec * 2 )); do
    if [[ -f "$file" ]] && grep -qE "$pattern" "$file" 2>/dev/null; then
      echo "  ready $label"
      return 0
    fi
    if [[ -n "$http_port" ]] && curl -fsS -m 1 "http://127.0.0.1:${http_port}/health/live" >/dev/null 2>&1; then
      if [[ -z "$tcp_port" ]] || (exec 3<>"/dev/tcp/127.0.0.1/${tcp_port}") 2>/dev/null; then
        echo "  ready $label (http=${http_port}${tcp_port:+ tcp=${tcp_port}})"
        return 0
      fi
    fi
    sleep 0.5
    waited=$((waited + 1))
  done
  echo "ERROR: $label 未在 ${timeout_sec}s 内就绪，请看 $file"
  return 1
}

echo "== LunaServer formal start (2×gw + 2×logic + 2×gamedb + globalservice + session×2) =="
LUNASERVER_INSTANCE_ID=sess-0 start_proc "$SESSION_BIN" session "$RUN_DIR/logs/session.log" \
  sess-0 "127.0.0.1:${SESSION}" "$HTTP_S" - "$HTTP_S" "$SESSION"
if [[ -n "${SESSION2}" ]]; then
  LUNASERVER_INSTANCE_ID=sess-1 start_proc "$SESSION_BIN" session "$RUN_DIR/logs/session1.log" \
    sess-1 "127.0.0.1:${SESSION2}" "$HTTP_S2" - "$HTTP_S2" "$SESSION2"
fi
# 监控页需从公网 EIP:8094 打开；仅 gamedb-0 的 HTTP 管理口离开 loopback。
# MONITOR_OPEN=1：/monitor 及只读 API 公网免令牌；/gm 等仍要 token。
LUNASERVER_HTTP_BIND=0.0.0.0 LUNASERVER_ALLOW_PUBLIC_BIND=1 LUNASERVER_HTTP_MONITOR_OPEN=1 \
  LUNASERVER_INSTANCE_ID=gamedb-0 start_proc "$GAMEDB_BIN" gamedb "$RUN_DIR/logs/gamedb0.log" \
  gamedb-0 "127.0.0.1:${GAMEDB0}" "$HTTP_D0" - "$HTTP_D0" "$GAMEDB0"
LUNASERVER_INSTANCE_ID=gamedb-1 start_proc "$GAMEDB_BIN" gamedb "$RUN_DIR/logs/gamedb1.log" \
  gamedb-1 "127.0.0.1:${GAMEDB1}" "$HTTP_D1" - "$HTTP_D1" "$GAMEDB1"
wait_ready session "$RUN_DIR/logs/session.log" \
  'SessionBrpcServer\(\+Auth\) listening|SessionBrpcServer listening|role=session' "$HTTP_S" "$SESSION"
if [[ -n "${SESSION2}" ]]; then
  wait_ready session1 "$RUN_DIR/logs/session1.log" \
    'SessionBrpcServer\(\+Auth\) listening|SessionBrpcServer listening|role=session' "$HTTP_S2" "$SESSION2"
fi
wait_ready gamedb0 "$RUN_DIR/logs/gamedb0.log" 'GameDbBrpcServer listening|role=gamedb' "$HTTP_D0" "$GAMEDB0"
wait_ready gamedb1 "$RUN_DIR/logs/gamedb1.log" 'GameDbBrpcServer listening|role=gamedb' "$HTTP_D1" "$GAMEDB1"

LUNASERVER_INSTANCE_ID=globalservice-1 start_proc "$WORLD_BIN" globalservice "$RUN_DIR/logs/globalservice.log" \
  globalservice-1 "127.0.0.1:${WORLD}" "$HTTP_W" - "$HTTP_W"
LUNASERVER_INSTANCE_ID=gl-0 start_proc "$LOGIC_BIN" gamelogic "$RUN_DIR/logs/logic0.log" \
  gl-0 "127.0.0.1:${LOGIC0}" "$HTTP_L0" - "$HTTP_L0" "$LOGIC0"
LUNASERVER_INSTANCE_ID=gl-1 start_proc "$LOGIC_BIN" gamelogic "$RUN_DIR/logs/logic1.log" \
  gl-1 "127.0.0.1:${LOGIC1}" "$HTTP_L1" - "$HTTP_L1" "$LOGIC1"
wait_ready globalservice "$RUN_DIR/logs/globalservice.log" 'GlobalServiceBrpcServer listening|role=globalservice' "$HTTP_W" "$WORLD"
wait_ready gamelogic0 "$RUN_DIR/logs/logic0.log" 'GameLogicBrpcServer listening|role=gamelogic' "$HTTP_L0" "$LOGIC0"
wait_ready gamelogic1 "$RUN_DIR/logs/logic1.log" 'GameLogicBrpcServer listening|role=gamelogic' "$HTTP_L1" "$LOGIC1"

LUNASERVER_INSTANCE_ID=gw-0 start_proc "$GW_BIN" gateway "$RUN_DIR/logs/gw0.log" \
  gw-0 - "$HTTP_G0" "$GAME_G0" "$HTTP_G0" "$GAME_G0"
LUNASERVER_INSTANCE_ID=gw-1 start_proc "$GW_BIN" gateway "$RUN_DIR/logs/gw1.log" \
  gw-1 - "$HTTP_G1" "$GAME_G1" "$HTTP_G1" "$GAME_G1"
wait_ready gateway0 "$RUN_DIR/logs/gw0.log" 'GameTcpGateway ready|Game protobuf TCP' "$HTTP_G0" "$GAME_G0"
wait_ready gateway1 "$RUN_DIR/logs/gw1.log" 'GameTcpGateway ready|Game protobuf TCP' "$HTTP_G1" "$GAME_G1"
wait_ready gw0_push "$RUN_DIR/logs/gw0.log" 'GatewayPushServer listening' "$HTTP_G0" "$PUSH_G0"
wait_ready gw1_push "$RUN_DIR/logs/gw1.log" 'GatewayPushServer listening' "$HTTP_G1" "$PUSH_G1"

if [[ -x "$ROOT/scripts/dump_parked_sockets.sh" ]]; then
  mkdir -p "$RUN_DIR/parked-ss" "$RUN_DIR/logs"
  nohup "$ROOT/scripts/dump_parked_sockets.sh" --watch "$RUN_DIR/parked-ss" \
    >>"$RUN_DIR/logs/parked-ss.log" 2>&1 &
  echo $! >>"$RUN_DIR/pids"
  echo "  parked socket watcher pid=$! dir=$RUN_DIR/parked-ss"
fi

if [[ -x "$ROOT/scripts/sync_prometheus_sd.sh" ]]; then
  "$ROOT/scripts/sync_prometheus_sd.sh" || true
fi

cat >"$RUN_DIR/CLIENT.txt" <<EOF
# Windows / 测试客户端连接信息（LunaServer Gateway ×2）
Host=${ADVERTISE_HOST}
Port=${GAME_G0}
PortAlt=${GAME_G1}
# 任选一个 Gateway 游戏口；生产建议 L4 LB/VIP，勿写死单机端口
# 安全组只放行 GameTCP ${GAME_G0},${GAME_G1}（HTTP/Push 不对公网）
# 内网 Push Logic→Gateway: ${PUSH_G0}/${PUSH_G1}
Protocol=TCP ProtoFraming + game.proto
LoginPath=Client→Gateway→Auth→Session.AcquireSession→GameLogic.BindPlayer
# 本机观察页（HTTP 管理口默认不对公网；经 nginx /lunaserver/ 反代）
MetricsUI=http://127.0.0.1:${HTTP_D0}/monitor
MetricsBackend=Prometheus job=lunaserver (file_sd from inventory.tsv)
EOF

echo
echo "=============================================="
echo "  客户端请连接 Gateway（二选一）"
echo "  Host  : ${ADVERTISE_HOST}"
echo "  Port0 : ${GAME_G0}   ← 推荐默认"
echo "  Port1 : ${GAME_G1}"
echo "  安全组只需 TCP ${GAME_G0},${GAME_G1}"
echo "  登录: Gateway→Auth→Session→BindPlayer"
echo "  观察页: http://${ADVERTISE_HOST}:${HTTP_D0}/monitor  （公网免令牌；本机也可用 127.0.0.1）"
echo "  采集  : /etc/prometheus/file_sd/lunaserver.json  ← scripts/sync_prometheus_sd.sh"
echo "=============================================="
echo
echo "拓扑: 2×gateway + 2×gamelogic + 2×gamedb + globalservice + session×2(+Auth)"
echo "连接信息: $RUN_DIR/CLIENT.txt"
echo "日志目录: $RUN_DIR/logs/"
echo "停止命令: ./scripts/stop_formal.sh"
echo
echo "全部角色已后台启动。"
