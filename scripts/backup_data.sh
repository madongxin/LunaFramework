#!/usr/bin/env bash
# LunaServer MySQL + Redis 定时全量备份脚本（支持 SHA-256 清单与历史保留清理）
# 用法:
#   ./scripts/backup_data.sh [--out-dir /var/backups/lunaserver] [--skip-redis] [--skip-mysql]
# 环境变量:
#   LUNASERVER_BACKUP_DIR   备份根目录（默认 <repo>/backups）
#   LUNASERVER_BACKUP_KEEP  保留最近 N 份备份（默认 14）
#   LUNASERVER_MYSQL_CNF    MySQL 配置文件（默认 config/mysql.cnf）
#   LUNASERVER_REDIS_CNF    Redis 配置文件（默认 config/redis.cnf）
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_ROOT="${LUNASERVER_BACKUP_DIR:-$ROOT/backups}"
KEEP_N="${LUNASERVER_BACKUP_KEEP:-14}"
MYSQL_CNF="${LUNASERVER_MYSQL_CNF:-$ROOT/config/mysql.cnf}"
REDIS_CNF="${LUNASERVER_REDIS_CNF:-$ROOT/config/redis.cnf}"
DO_MYSQL=1
DO_REDIS=1

while [[ $# -gt 0 ]]; do
  case "$1" in
    --out-dir) OUT_ROOT="$2"; shift 2 ;;
    --keep) KEEP_N="$2"; shift 2 ;;
    --skip-mysql) DO_MYSQL=0; shift ;;
    --skip-redis) DO_REDIS=0; shift ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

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

sha256_file() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | awk '{print $1}'
  else
    shasum -a 256 "$1" | awk '{print $1}'
  fi
}

STAMP="$(date +%Y%m%d-%H%M%S)"
SNAP_DIR="$OUT_ROOT/$STAMP"
mkdir -p "$SNAP_DIR"

MYSQL_SHA=""
MYSQL_FILE=""
if [[ "$DO_MYSQL" -eq 1 ]]; then
  command -v mysqldump >/dev/null 2>&1 || { echo "ERROR: mysqldump not found" >&2; exit 1; }
  DB_HOST="${LUNASERVER_MYSQL_HOST:-$(read_cnf "$MYSQL_CNF" ip)}"
  DB_PORT="${LUNASERVER_MYSQL_PORT:-$(read_cnf "$MYSQL_CNF" port)}"
  DB_USER="${LUNASERVER_MYSQL_USER:-$(read_cnf "$MYSQL_CNF" username)}"
  DB_PASS="${LUNASERVER_MYSQL_PASSWORD:-$(read_cnf "$MYSQL_CNF" password)}"
  DB_NAME="${LUNASERVER_MYSQL_DB:-$(read_cnf "$MYSQL_CNF" dbname)}"
  DB_HOST="${DB_HOST:-127.0.0.1}"
  DB_PORT="${DB_PORT:-3306}"
  DB_USER="${DB_USER:-root}"
  DB_NAME="${DB_NAME:-lunaserver}"

  MYSQL_FILE="mysql_${DB_NAME}.sql.gz"
  DUMP_FLAGS=(--single-transaction --routines --triggers --quick --set-gtid-purged=OFF)
  echo "[backup] dumping MySQL ${DB_USER}@${DB_HOST}:${DB_PORT}/${DB_NAME} ..."
  if ! MYSQL_PWD="$DB_PASS" mysqldump -h "$DB_HOST" -P "$DB_PORT" -u "$DB_USER" \
       "${DUMP_FLAGS[@]}" --source-data=2 "$DB_NAME" 2>/dev/null | gzip -c > "$SNAP_DIR/$MYSQL_FILE"; then
    MYSQL_PWD="$DB_PASS" mysqldump -h "$DB_HOST" -P "$DB_PORT" -u "$DB_USER" \
       "${DUMP_FLAGS[@]}" "$DB_NAME" | gzip -c > "$SNAP_DIR/$MYSQL_FILE"
  fi
  MYSQL_SHA="$(sha256_file "$SNAP_DIR/$MYSQL_FILE")"
  echo "[backup] MySQL ok: $SNAP_DIR/$MYSQL_FILE sha256=${MYSQL_SHA:0:16}"
fi

REDIS_SHA=""
REDIS_FILE=""
if [[ "$DO_REDIS" -eq 1 ]]; then
  command -v redis-cli >/dev/null 2>&1 || { echo "ERROR: redis-cli not found" >&2; exit 1; }
  R_HOST="${LUNASERVER_REDIS_HOST:-$(read_cnf "$REDIS_CNF" host)}"
  R_PORT="${LUNASERVER_REDIS_PORT:-$(read_cnf "$REDIS_CNF" port)}"
  R_PASS="${LUNASERVER_REDIS_PASSWORD:-$(read_cnf "$REDIS_CNF" password)}"
  R_HOST="${R_HOST:-127.0.0.1}"
  R_PORT="${R_PORT:-6379}"

  REDIS_FILE="redis_${R_PORT}.rdb"
  echo "[backup] dumping Redis ${R_HOST}:${R_PORT} via --rdb ..."
  if [[ -n "$R_PASS" ]]; then
    REDISCLI_AUTH="$R_PASS" redis-cli -h "$R_HOST" -p "$R_PORT" --rdb "$SNAP_DIR/$REDIS_FILE"
  else
    redis-cli -h "$R_HOST" -p "$R_PORT" --rdb "$SNAP_DIR/$REDIS_FILE"
  fi
  REDIS_SHA="$(sha256_file "$SNAP_DIR/$REDIS_FILE")"
  echo "[backup] Redis ok: $SNAP_DIR/$REDIS_FILE sha256=${REDIS_SHA:0:16}"
fi

GIT_SHA="$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo unknown)"
cat > "$SNAP_DIR/manifest.json" <<EOF
{
  "timestamp": "$STAMP",
  "git_sha": "$GIT_SHA",
  "mysql_file": "$MYSQL_FILE",
  "mysql_sha256": "$MYSQL_SHA",
  "redis_file": "$REDIS_FILE",
  "redis_sha256": "$REDIS_SHA"
}
EOF

# 保留最近 KEEP_N 份备份目录
if [[ "$KEEP_N" -gt 0 ]]; then
  mapfile -t DIRS < <(find "$OUT_ROOT" -maxdepth 1 -mindepth 1 -type d -name '20[0-9][0-9]*' | sort -r)
  if [[ "${#DIRS[@]}" -gt "$KEEP_N" ]]; then
    for ((i = KEEP_N; i < ${#DIRS[@]}; ++i)); do
      echo "[backup] pruning old backup: ${DIRS[$i]}"
      rm -rf "${DIRS[$i]}"
    done
  fi
fi

echo "[backup] DONE snapshot=$SNAP_DIR"
