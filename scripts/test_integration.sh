#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
# shellcheck disable=SC1090
source "$ROOT/scripts/test_isolation_env.sh"
require_test_isolation
# 集成项：依赖隔离的 Redis/MySQL；不可用必须失败（禁止 SKIP→成功）
wait_redis() {
  local i
  command -v redis-cli >/dev/null 2>&1 || { echo "ERROR: redis-cli missing"; exit 1; }
  for i in $(seq 1 30); do
    if [[ -n "${LUNASERVER_TEST_REDIS_PASSWORD}" ]]; then
      redis-cli -h "$LUNASERVER_TEST_REDIS_HOST" -p "$LUNASERVER_TEST_REDIS_PORT" \
        -a "$LUNASERVER_TEST_REDIS_PASSWORD" --no-auth-warning ping 2>/dev/null | grep -q PONG && return 0
    else
      redis-cli -h "$LUNASERVER_TEST_REDIS_HOST" -p "$LUNASERVER_TEST_REDIS_PORT" \
        ping 2>/dev/null | grep -q PONG && return 0
    fi
    sleep 1
    [[ "$i" -eq 30 ]] && break
  done
  echo "ERROR: isolated Redis ${LUNASERVER_TEST_REDIS_HOST}:${LUNASERVER_TEST_REDIS_PORT} not ready"
  exit 1
}
wait_mysql() {
  local i
  command -v mysql >/dev/null 2>&1 || { echo "ERROR: mysql client missing"; exit 1; }
  for i in $(seq 1 30); do
    if python3 - <<'PY'
import os, subprocess
host=os.environ["LUNASERVER_TEST_MYSQL_HOST"]
port=os.environ["LUNASERVER_TEST_MYSQL_PORT"]
user=os.environ["LUNASERVER_TEST_MYSQL_USER"]
pw=os.environ["LUNASERVER_TEST_MYSQL_PASSWORD"]
db=os.environ["LUNASERVER_TEST_MYSQL_DB"]
if port in ("3306",) or db in ("lunaserver", "metrics"):
    raise SystemExit(1)
cmd=["mysql","-h",host,"-P",str(port),"-u",user,db,"-e","SELECT 1"]
if pw:
    cmd.insert(-2, "-p"+pw)
raise SystemExit(0 if subprocess.call(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)==0 else 1)
PY
    then
      return 0
    fi
    sleep 1
    [[ "$i" -eq 30 ]] && break
  done
  echo "ERROR: isolated MySQL ${LUNASERVER_TEST_MYSQL_HOST}:${LUNASERVER_TEST_MYSQL_PORT}/${LUNASERVER_TEST_MYSQL_DB} not ready"
  exit 1
}
wait_redis
wait_mysql
"$ROOT/scripts/test_migrate_db.sh"
"$ROOT/scripts/migrate_db.sh"
./scripts/test_placement.sh
if [[ ! -x ./build/test/map_occupancy_test ]]; then
  echo "ERROR: missing map_occupancy_test"
  exit 1
fi
./build/test/map_occupancy_test
./build/test/session_store_test
./build/test/player_transfer_test
./build/test/placement_recovery_test
./build/test/phase3_discovery_test
./scripts/test_push_reconnect.sh
./build/test/push_ack_redis_test
./build/test/push_full_snapshot_test

# 阶段一必需 MySQL 门禁：不可用必须失败
if [[ ! -x ./build/test/gamedb_snapshot_idempotency_test ]]; then
  echo "ERROR: missing gamedb_snapshot_idempotency_test"
  exit 1
fi
./build/test/gamedb_snapshot_idempotency_test
./build/test/gamedb_mutation_idempotency_test
./build/test/gamedb_mutation_atomicity_test
./build/test/gamedb_unknown_result_test
if [[ ! -x ./build/test/phase3_gamedb_asset_test ]]; then
  echo "ERROR: missing phase3_gamedb_asset_test"
  exit 1
fi
./build/test/phase3_gamedb_asset_test
if [[ ! -x ./build/test/gamedb_mail_claim_test ]]; then
  echo "ERROR: missing gamedb_mail_claim_test"
  exit 1
fi
./build/test/gamedb_mail_claim_test
if [[ ! -x ./build/test/player_profile_store_test ]]; then
  echo "ERROR: missing player_profile_store_test"
  exit 1
fi
./build/test/player_profile_store_test
if [[ ! -x ./build/test/friend_store_test ]]; then
  echo "ERROR: missing friend_store_test"
  exit 1
fi
./build/test/friend_store_test
if [[ ! -x ./build/test/last_safe_position_store_test ]]; then
  echo "ERROR: missing last_safe_position_store_test"
  exit 1
fi
./build/test/last_safe_position_store_test
if [[ ! -x ./build/test/player_mail_send_test ]]; then
  echo "ERROR: missing player_mail_send_test"
  exit 1
fi
./build/test/player_mail_send_test
if [[ ! -x ./build/test/healthy_logic_refresh_test ]]; then
  echo "ERROR: missing healthy_logic_refresh_test"
  exit 1
fi
./build/test/healthy_logic_refresh_test
./build/test/session_grace_cas_test
./build/test/reconnect_transaction_test
./build/test/redis_pool_shutdown_test
./build/test/refresh_token_race_test
./build/test/auth_token_store_test
echo "test_integration.sh PASS"
