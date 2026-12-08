#!/usr/bin/env bash
# LunaServer 单实例平滑排空与滚动升级助手
# 用法:
#   ./scripts/rolling_upgrade.sh --admin-url http://127.0.0.1:8082 \
#       --gm-cookie "gm_sid=<sid>" --timeout 30 \
#       --restart-cmd "systemctl restart lunaserver-gamelogic@1"
# 流程:
#   1. POST /api/admin/drain 摘流（/health/ready 立即返回 503，停止新流量进入）
#   2. 轮询 GET /api/admin/drain 直到 active_count==0 或超时
#   3. 执行 --restart-cmd 替换并拉起新版本进程
#   4. 轮询 GET /health/ready 直到返回 200 OK，否则中止滚动升级
set -euo pipefail

ADMIN_URL=""
GM_COOKIE=""
TIMEOUT_SEC=30
READY_TIMEOUT_SEC=60
RESTART_CMD=""
REASON="rolling_upgrade"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --admin-url) ADMIN_URL="${2%/}"; shift 2 ;;
    --gm-cookie) GM_COOKIE="$2"; shift 2 ;;
    --timeout) TIMEOUT_SEC="$2"; shift 2 ;;
    --ready-timeout) READY_TIMEOUT_SEC="$2"; shift 2 ;;
    --restart-cmd) RESTART_CMD="$2"; shift 2 ;;
    --reason) REASON="$2"; shift 2 ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

[[ -n "$ADMIN_URL" ]] || { echo "ERROR: --admin-url required" >&2; exit 2; }
command -v curl >/dev/null 2>&1 || { echo "ERROR: curl missing" >&2; exit 1; }
command -v python3 >/dev/null 2>&1 || { echo "ERROR: python3 missing" >&2; exit 1; }

CURL_AUTH=()
if [[ -n "$GM_COOKIE" ]]; then
  CURL_AUTH=(-H "Cookie: $GM_COOKIE")
fi

echo "[rolling] 1/4 draining $ADMIN_URL (timeout=${TIMEOUT_SEC}s reason=$REASON) ..."
curl -sfS -X POST "${CURL_AUTH[@]}" \
  -H "Content-Type: application/json" \
  -d "{\"action\":\"begin\",\"reason\":\"$REASON\",\"timeout_sec\":$TIMEOUT_SEC}" \
  "$ADMIN_URL/api/admin/drain" >/dev/null

echo "[rolling] 2/4 waiting for active_count == 0 ..."
START_TS="$(date +%s)"
while true; do
  BODY="$(curl -sfS "$ADMIN_URL/api/admin/drain" || echo '{}')"
  ACTIVE="$(python3 -c 'import json,sys; d=json.loads(sys.argv[1]); print(d.get("active_count", -1))' "$BODY")"
  echo "  active_count=$ACTIVE"
  if [[ "$ACTIVE" == "0" ]]; then
    echo "[rolling] node drained cleanly"
    break
  fi
  NOW_TS="$(date +%s)"
  if (( NOW_TS - START_TS >= TIMEOUT_SEC )); then
    echo "[rolling] WARN: drain timeout reached with active_count=$ACTIVE; proceeding"
    break
  fi
  sleep 1
done

if [[ -n "$RESTART_CMD" ]]; then
  echo "[rolling] 3/4 running restart command: $RESTART_CMD"
  bash -c "$RESTART_CMD"
else
  echo "[rolling] 3/4 no --restart-cmd provided; skipping restart step"
fi

echo "[rolling] 4/4 waiting for $ADMIN_URL/health/ready == 200 (timeout=${READY_TIMEOUT_SEC}s) ..."
START_TS="$(date +%s)"
while true; do
  if curl -sf --max-time 2 "$ADMIN_URL/health/ready" >/dev/null 2>&1; then
    echo "[rolling] READY OK: $ADMIN_URL"
    exit 0
  fi
  NOW_TS="$(date +%s)"
  if (( NOW_TS - START_TS >= READY_TIMEOUT_SEC )); then
    echo "ERROR: $ADMIN_URL failed to become ready within ${READY_TIMEOUT_SEC}s" >&2
    exit 1
  fi
  sleep 1
done
