#!/usr/bin/env bash
# 集成测试隔离门禁。由 test_integration.sh / test_migrate_db.sh 等 source。
# 未设置专用端口、库名和 Redis 前缀，或仍指向 3306 / 6379 / lunaserver / metrics /
# lunaserver:dev: / lunaserver:prod: 时失败。
# 不读取、不改写 config/redis.cnf 与 config/mysql.cnf，也不碰正式库。
#
# 调用方必须先设置 ROOT。密码允许为空，但变量本身必须已设置。

require_test_isolation() {
  local missing=0
  local name
  for name in \
    LUNASERVER_TEST_REDIS_HOST \
    LUNASERVER_TEST_REDIS_PORT \
    LUNASERVER_TEST_REDIS_PREFIX \
    LUNASERVER_TEST_MYSQL_HOST \
    LUNASERVER_TEST_MYSQL_PORT \
    LUNASERVER_TEST_MYSQL_USER \
    LUNASERVER_TEST_MYSQL_DB
  do
    if [[ -z "${!name:-}" ]]; then
      echo "ERROR: $name is required for integration tests" >&2
      missing=1
    fi
  done
  if [[ -z "${LUNASERVER_TEST_REDIS_PASSWORD+x}" ]]; then
    echo "ERROR: LUNASERVER_TEST_REDIS_PASSWORD must be set (empty allowed)" >&2
    missing=1
  fi
  if [[ -z "${LUNASERVER_TEST_MYSQL_PASSWORD+x}" ]]; then
    echo "ERROR: LUNASERVER_TEST_MYSQL_PASSWORD must be set (empty allowed)" >&2
    missing=1
  fi
  if [[ "$missing" -ne 0 ]]; then
    echo "ERROR: see docs/unfreeze/testing_env.md" >&2
    return 1
  fi

  if [[ "$LUNASERVER_TEST_REDIS_PORT" == "6379" || "$LUNASERVER_TEST_MYSQL_PORT" == "3306" ]]; then
    echo "ERROR: refusing shared port Redis=${LUNASERVER_TEST_REDIS_PORT} MySQL=${LUNASERVER_TEST_MYSQL_PORT} (3306 and 6379 are not isolated)" >&2
    return 1
  fi
  if [[ "$LUNASERVER_TEST_MYSQL_DB" == "lunaserver" || "$LUNASERVER_TEST_MYSQL_DB" == "metrics" ]]; then
    echo "ERROR: refusing database ${LUNASERVER_TEST_MYSQL_DB} (use a dedicated name, not lunaserver or metrics)" >&2
    return 1
  fi

  local pfx="$LUNASERVER_TEST_REDIS_PREFIX"
  case "$pfx" in
    *: ) ;;
    *) pfx="${pfx}:" ;;
  esac
  case "$pfx" in
    lunaserver:dev:|lunaserver:prod:)
      echo "ERROR: refusing redis prefix $pfx" >&2
      return 1
      ;;
  esac
  export LUNASERVER_TEST_REDIS_PREFIX="$pfx"
  export LUNASERVER_TEST_ISOLATION=1

  # ROOT 由调用方在 source 之前设置。
  # shellcheck disable=SC2154
  local dir="${LUNASERVER_TEST_ISOLATION_DIR:-${ROOT}/run/test-isolation}"
  mkdir -p "$dir"
  local prefix_bare="${pfx%:}"
  cat >"$dir/redis.cnf" <<EOF
ip=${LUNASERVER_TEST_REDIS_HOST}
port=${LUNASERVER_TEST_REDIS_PORT}
password=${LUNASERVER_TEST_REDIS_PASSWORD}
session_ttl_sec=7200
session_ttl_long_sec=86400
session_grace_sec=45
redis_pool_size=8
key_prefix=${prefix_bare}
EOF
  cat >"$dir/mysql.cnf" <<EOF
ip=${LUNASERVER_TEST_MYSQL_HOST}
port=${LUNASERVER_TEST_MYSQL_PORT}
username=${LUNASERVER_TEST_MYSQL_USER}
password=${LUNASERVER_TEST_MYSQL_PASSWORD}
dbname=${LUNASERVER_TEST_MYSQL_DB}
initSize=2
maxSize=8
maxIdleTime=60
maxConnectionTimeQue=3000
EOF
  export LUNASERVER_TEST_REDIS_CNF="$dir/redis.cnf"
  export LUNASERVER_TEST_MYSQL_CNF="$dir/mysql.cnf"
  export LUNASERVER_MYSQL_CNF="$dir/mysql.cnf"
  export LUNASERVER_MYSQL_HOST="$LUNASERVER_TEST_MYSQL_HOST"
  export LUNASERVER_MYSQL_PORT="$LUNASERVER_TEST_MYSQL_PORT"
  export LUNASERVER_MYSQL_USER="$LUNASERVER_TEST_MYSQL_USER"
  export LUNASERVER_MYSQL_PASSWORD="$LUNASERVER_TEST_MYSQL_PASSWORD"
  export LUNASERVER_MYSQL_DB="$LUNASERVER_TEST_MYSQL_DB"
  echo "test isolation: redis ${LUNASERVER_TEST_REDIS_HOST}:${LUNASERVER_TEST_REDIS_PORT} prefix=${pfx} mysql ${LUNASERVER_TEST_MYSQL_HOST}:${LUNASERVER_TEST_MYSQL_PORT} db=${LUNASERVER_TEST_MYSQL_DB}"
}
