#!/usr/bin/env bash
# LunaServer MySQL Schema 迁移与校验脚本
# 用法:
#   ./scripts/db_migrate.sh status          # 查看当前数据库已应用与待应用版本
#   ./scripts/db_migrate.sh up              # 顺序执行所有未应用的 *_up.sql 迁移
#   ./scripts/db_migrate.sh verify          # 仅校验版本完整与 SHA-256 校验和无漂移
#   ./scripts/db_migrate.sh baseline [VER]  # 为存量手工建表库写入基准版本记录（默认至最新）
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
MIG_DIR="${LUNASERVER_MIGRATIONS_DIR:-$ROOT_DIR/config/migrations}"
MYSQL_CNF="${LUNASERVER_MYSQL_CNF:-$ROOT_DIR/config/mysql.cnf}"

read_cnf_val() {
  local key="$1"
  if [[ -f "$MYSQL_CNF" ]]; then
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
    ' "$MYSQL_CNF"
  fi
}

DB_HOST="${MYSQL_HOST:-$(read_cnf_val ip)}"
DB_PORT="${MYSQL_PORT:-$(read_cnf_val port)}"
DB_USER="${MYSQL_USER:-$(read_cnf_val username)}"
DB_PASS="${MYSQL_PASSWORD:-$(read_cnf_val password)}"
DB_NAME="${MYSQL_DB:-$(read_cnf_val dbname)}"

DB_HOST="${DB_HOST:-127.0.0.1}"
DB_PORT="${DB_PORT:-3306}"
DB_USER="${DB_USER:-root}"
DB_NAME="${DB_NAME:-lunaserver}"

mysql_cmd() {
  MYSQL_PWD="$DB_PASS" mysql -h "$DB_HOST" -P "$DB_PORT" -u "$DB_USER" "$DB_NAME" --batch --skip-column-names "$@"
}

ensure_table() {
  mysql_cmd -e "CREATE TABLE IF NOT EXISTS schema_migrations (
    version INT NOT NULL PRIMARY KEY,
    name VARCHAR(128) NOT NULL,
    checksum VARCHAR(64) NOT NULL,
    applied_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP
  ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;"
}

file_sha256() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | awk '{print $1}'
  else
    shasum -a 256 "$1" | awk '{print $1}'
  fi
}

list_migrations() {
  find "$MIG_DIR" -maxdepth 1 -type f -name '[0-9]*_*_up.sql' -printf '%f\n' | sort -t_ -k1,1n
}

parse_version() {
  echo "$1" | awk -F'_' '{print $1 + 0}'
}

parse_name() {
  local base="$1"
  base="${base#*_}"
  echo "${base%_up.sql}"
}

load_applied() {
  mysql_cmd -e "SELECT version, checksum FROM schema_migrations ORDER BY version ASC;" 2>/dev/null || true
}

cmd="${1:-status}"
shift || true

case "$cmd" in
  status)
    ensure_table
    declare -A applied
    while read -r ver cks; do
      [[ -n "${ver:-}" ]] && applied["$ver"]="$cks"
    done < <(load_applied)
    echo "Database: ${DB_USER}@${DB_HOST}:${DB_PORT}/${DB_NAME}"
    echo "Migrations dir: $MIG_DIR"
    while read -r f; do
      [[ -z "$f" ]] && continue
      ver="$(parse_version "$f")"
      name="$(parse_name "$f")"
      sha="$(file_sha256 "$MIG_DIR/$f")"
      if [[ -n "${applied[$ver]:-}" ]]; then
        if [[ "${applied[$ver]}" == "$sha" ]]; then
          printf "  [APPLIED]  %04d  %-32s  %s\n" "$ver" "$name" "${sha:0:12}"
        else
          printf "  [DRIFT!!]  %04d  %-32s  db=%s disk=%s\n" "$ver" "$name" "${applied[$ver]:0:12}" "${sha:0:12}"
        fi
      else
        printf "  [PENDING]  %04d  %-32s  %s\n" "$ver" "$name" "${sha:0:12}"
      fi
    done < <(list_migrations)
    ;;

  verify)
    declare -A applied
    while read -r ver cks; do
      [[ -n "${ver:-}" ]] && applied["$ver"]="$cks"
    done < <(load_applied)
    fail=0
    while read -r f; do
      [[ -z "$f" ]] && continue
      ver="$(parse_version "$f")"
      name="$(parse_name "$f")"
      sha="$(file_sha256 "$MIG_DIR/$f")"
      if [[ -z "${applied[$ver]:-}" ]]; then
        echo "MISSING migration $ver ($name)" >&2
        fail=1
      elif [[ "${applied[$ver]}" != "$sha" ]]; then
        echo "CHECKSUM DRIFT on migration $ver ($name): db=${applied[$ver]} disk=$sha" >&2
        fail=1
      fi
    done < <(list_migrations)
    if [[ "$fail" -ne 0 ]]; then
      echo "Schema verify FAILED." >&2
      exit 1
    fi
    echo "Schema verify OK."
    ;;

  up)
    ensure_table
    declare -A applied
    while read -r ver cks; do
      [[ -n "${ver:-}" ]] && applied["$ver"]="$cks"
    done < <(load_applied)
    applied_count=0
    while read -r f; do
      [[ -z "$f" ]] && continue
      ver="$(parse_version "$f")"
      name="$(parse_name "$f")"
      sha="$(file_sha256 "$MIG_DIR/$f")"
      if [[ -n "${applied[$ver]:-}" ]]; then
        if [[ "${applied[$ver]}" != "$sha" ]]; then
          echo "ERROR: checksum drift on already-applied migration $ver ($name)" >&2
          exit 1
        fi
        continue
      fi
      echo "Applying migration $ver ($name)..."
      mysql_cmd < "$MIG_DIR/$f"
      mysql_cmd -e "INSERT INTO schema_migrations (version, name, checksum) VALUES ($ver, '$name', '$sha');"
      applied_count=$((applied_count + 1))
    done < <(list_migrations)
    echo "Done. Applied $applied_count migration(s)."
    ;;

  baseline)
    target_ver="${1:-999999999}"
    ensure_table
    while read -r f; do
      [[ -z "$f" ]] && continue
      ver="$(parse_version "$f")"
      (( ver > target_ver )) && continue
      name="$(parse_name "$f")"
      sha="$(file_sha256 "$MIG_DIR/$f")"
      mysql_cmd -e "INSERT IGNORE INTO schema_migrations (version, name, checksum) VALUES ($ver, '$name', '$sha');"
      echo "Baselined migration $ver ($name)"
    done < <(list_migrations)
    ;;

  *)
    echo "Usage: $0 {status|up|verify|baseline [version]}" >&2
    exit 2
    ;;
esac
