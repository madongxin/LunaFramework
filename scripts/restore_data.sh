#!/usr/bin/env bash
# LunaServer MySQL + Redis 备份校验与恢复脚本
# 用法:
#   ./scripts/restore_data.sh <backup_snapshot_dir> [--verify-only] [--confirm-overwrite] [--target-db <db>]
# 说明:
#   - 默认仅做 manifest 与 SHA-256 完整性校验；必须显式传 --confirm-overwrite 才会覆盖目标库。
#   - Redis RDB 需在停服/停 Redis 实例后替换 dump.rdb，本脚本输出安全操作步骤或写入 --redis-rdb-target。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MYSQL_CNF="${LUNASERVER_MYSQL_CNF:-$ROOT/config/mysql.cnf}"
SNAP_DIR="${1:-}"
[[ -n "$SNAP_DIR" && -d "$SNAP_DIR" ]] || {
  echo "Usage: $0 <backup_snapshot_dir> [--verify-only] [--confirm-overwrite] [--target-db <db>] [--redis-rdb-target <path>]" >&2
  exit 2
}
shift

VERIFY_ONLY=0
CONFIRM_OVERWRITE=0
TARGET_DB=""
REDIS_TARGET=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --verify-only) VERIFY_ONLY=1; shift ;;
    --confirm-overwrite) CONFIRM_OVERWRITE=1; shift ;;
    --target-db) TARGET_DB="$2"; shift 2 ;;
    --redis-rdb-target) REDIS_TARGET="$2"; shift 2 ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

MANIFEST="$SNAP_DIR/manifest.json"
[[ -f "$MANIFEST" ]] || { echo "ERROR: missing $MANIFEST" >&2; exit 1; }

read_json_field() {
  python3 - "$MANIFEST" "$1" <<'PY'
import json, sys
doc = json.load(open(sys.argv[1]))
print(doc.get(sys.argv[2], ""))
PY
}

sha256_file() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | awk '{print $1}'
  else
    shasum -a 256 "$1" | awk '{print $1}'
  fi
}

MYSQL_FILE="$(read_json_field mysql_file)"
MYSQL_SHA="$(read_json_field mysql_sha256)"
REDIS_FILE="$(read_json_field redis_file)"
REDIS_SHA="$(read_json_field redis_sha256)"

if [[ -n "$MYSQL_FILE" ]]; then
  [[ -f "$SNAP_DIR/$MYSQL_FILE" ]] || { echo "ERROR: missing $SNAP_DIR/$MYSQL_FILE" >&2; exit 1; }
  ACTUAL="$(sha256_file "$SNAP_DIR/$MYSQL_FILE")"
  [[ "$ACTUAL" == "$MYSQL_SHA" ]] || { echo "ERROR: MySQL checksum mismatch expected=$MYSQL_SHA actual=$ACTUAL" >&2; exit 1; }
  echo "[restore] MySQL archive verified: $MYSQL_FILE (${ACTUAL:0:16})"
fi

if [[ -n "$REDIS_FILE" ]]; then
  [[ -f "$SNAP_DIR/$REDIS_FILE" ]] || { echo "ERROR: missing $SNAP_DIR/$REDIS_FILE" >&2; exit 1; }
  ACTUAL="$(sha256_file "$SNAP_DIR/$REDIS_FILE")"
  [[ "$ACTUAL" == "$REDIS_SHA" ]] || { echo "ERROR: Redis checksum mismatch expected=$REDIS_SHA actual=$ACTUAL" >&2; exit 1; }
  echo "[restore] Redis RDB verified: $REDIS_FILE (${ACTUAL:0:16})"
fi

if [[ "$VERIFY_ONLY" -eq 1 ]]; then
  echo "[restore] verify-only OK"
  exit 0
fi

if [[ "$CONFIRM_OVERWRITE" -ne 1 ]]; then
  echo "ERROR: refusing to overwrite target database without --confirm-overwrite" >&2
  exit 1
fi

read_cnf() {
  local file="$1" key="$2"
  [[ -f "$file" ]] || return 0
  awk -F'=' -v k="$key" '
    /^[[:space:]]*#/ { next }
    {
      gsub(/^[[:space:]]+|[[:space:]]+$/, "", $1)
      if ($1 == k) {
        val = substr($0, index($0, "=") + 1)
        gsub(/^[[:space:]]+|[[:space:]]+$/, "", val)
        print val
        exit
      }
    }
  ' "$file"
}

if [[ -n "$MYSQL_FILE" ]]; then
  DB_HOST="${LUNASERVER_MYSQL_HOST:-$(read_cnf "$MYSQL_CNF" ip)}"
  DB_PORT="${LUNASERVER_MYSQL_PORT:-$(read_cnf "$MYSQL_CNF" port)}"
  DB_USER="${LUNASERVER_MYSQL_USER:-$(read_cnf "$MYSQL_CNF" username)}"
  DB_PASS="${LUNASERVER_MYSQL_PASSWORD:-$(read_cnf "$MYSQL_CNF" password)}"
  DB_NAME="${TARGET_DB:-${LUNASERVER_MYSQL_DB:-$(read_cnf "$MYSQL_CNF" dbname)}}"
  DB_HOST="${DB_HOST:-127.0.0.1}"
  DB_PORT="${DB_PORT:-3306}"
  DB_USER="${DB_USER:-root}"
  DB_NAME="${DB_NAME:-lunaserver}"

  echo "[restore] restoring MySQL into ${DB_USER}@${DB_HOST}:${DB_PORT}/${DB_NAME} ..."
  MYSQL_PWD="$DB_PASS" mysql -h "$DB_HOST" -P "$DB_PORT" -u "$DB_USER" -e "CREATE DATABASE IF NOT EXISTS \`$DB_NAME\`;"
  gzip -dc "$SNAP_DIR/$MYSQL_FILE" | MYSQL_PWD="$DB_PASS" mysql -h "$DB_HOST" -P "$DB_PORT" -u "$DB_USER" "$DB_NAME"
  echo "[restore] MySQL restored OK"
fi

if [[ -n "$REDIS_FILE" ]]; then
  if [[ -n "$REDIS_TARGET" ]]; then
    cp -f "$SNAP_DIR/$REDIS_FILE" "$REDIS_TARGET"
    echo "[restore] copied Redis RDB to $REDIS_TARGET (restart redis-server to load)"
  else
    echo "[restore] Redis RDB ready at $SNAP_DIR/$REDIS_FILE"
    echo "          To restore Redis: stop redis-server, copy to dump.rdb, then start redis-server."
  fi
fi

echo "[restore] DONE"
