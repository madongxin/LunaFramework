#!/usr/bin/env bash
# 仅手工运行。使用本机 rh-mysql80、Redis 和合成数据，不读取正式数据库配置。
# 运行前完成 Debug 构建，确认该主机有足够内存且没有其他构建或测试。
cd "$(dirname "$0")/.." || exit 1
set -euo pipefail
umask 077
ulimit -c 0
t=$(mktemp -d /tmp/mc-isolated.XXXXXXXX)
base=/opt/rh/rh-mysql80/root/usr
test -x "$base/libexec/mysqld"
if ss -H -lnt | grep -Eq ':(33808|36381|38581) '; then echo "test port busy"; exit 2; fi
d=$(mktemp -d /tmp/mc-runner.XXXXXXXX)
chown mysql:mysql "$t"
mysqlpid=
redispid=
cleanup(){
  if [[ -n "$redispid" ]]; then kill -TERM "$redispid" 2>/dev/null || true; wait "$redispid" || true; fi
  if [[ -n "$mysqlpid" ]]; then kill -TERM "$mysqlpid" 2>/dev/null || true; wait "$mysqlpid" || true; fi
  if [[ "$t" =~ ^/tmp/mc-isolated\.[A-Za-z0-9]{8}$ && ! -L "$t" ]]; then rm -rf -- "$t"; fi
}
trap 'cleanup; if [[ "$d" =~ ^/tmp/mc-runner\.[A-Za-z0-9]{8}$ && ! -L "$d" ]]; then rm -rf -- "$d"; fi' EXIT
export LUNASERVER_TEST_MYSQL_CNF="$d/test-mysql.cnf"
export LUNASERVER_TEST_REDIS_CNF="$d/test-redis.cnf"
mkdir -p "$d/integration/build/test" "$d/integration/config"
cp --reflink=auto build/test/account_characters_integration "$d/integration/build/test/"
echo 'gamedb_addrs=127.0.0.1:38581' > "$d/integration/config/session.cnf"
cp config/player_profile_defaults.conf "$d/integration/config/"
pass=$(openssl rand -hex 24)
rpass=$(openssl rand -hex 24)
cat >"$LUNASERVER_TEST_MYSQL_CNF" <<EOF
port=33808
ip=127.0.0.1
username=mctest
password=$pass
dbname=mc_test
initSize=3
maxSize=6
maxIdleTime=30
maxConnectionTimeQue=2000
EOF
cat >"$LUNASERVER_TEST_REDIS_CNF" <<EOF
port=36381
ip=127.0.0.1
password=$rpass
key_prefix=mc:test:
redis_pool_size=6
EOF
printf "bind 127.0.0.1\nport 36381\nsave \"\"\nappendonly no\ndir %s\nrequirepass %s\n" "$t" "$rpass" > "$d/redis-test.conf"
redis-server "$d/redis-test.conf" >"$d/redistest.log" 2>&1 &
redispid=$!
common=("$base/libexec/mysqld" --no-defaults --basedir="$base" --user=mysql --datadir="$t/data" --socket="$t/test.sock" --pid-file="$t/mysql.pid" --mysqlx=OFF --secure-file-priv=NULL --skip-log-bin --innodb-buffer-pool-size=32M --innodb-log-file-size=8M --performance-schema=OFF --max-connections=15)
"${common[@]}" --initialize-insecure >"$d/mysql-init.log" 2>&1 || { tail "$d/mysql-init.log"; exit 4; }
cat >"$t/init.sql" <<EOF
ALTER USER 'root'@'localhost' IDENTIFIED BY '$pass';
CREATE DATABASE mc_test CHARACTER SET utf8mb4;
CREATE USER 'mctest'@'127.0.0.1' IDENTIFIED WITH mysql_native_password BY '$pass';
GRANT ALL ON mc_test.* TO 'mctest'@'127.0.0.1';
EOF
chown mysql:mysql "$t/init.sql"
"${common[@]}" --character-set-server=utf8mb4 --collation-server=utf8mb4_general_ci --port=33808 --bind-address=127.0.0.1 --init-file="$t/init.sql" >"$d/mysql-test.log" 2>&1 &
mysqlpid=$!
sql(){ MYSQL_PWD="$pass" "$base/bin/mysql" --no-defaults -uroot --protocol=socket --socket="$t/test.sock" --default-character-set=utf8mb4 -NB mc_test "$@"; }
for n in {1..50}; do if sql -e 'SELECT 1' >/dev/null 2>&1; then break; fi; sleep 0.5; done
kill -0 "$mysqlpid"; kill -0 "$redispid"
test "$(sql -e 'SELECT @@port')" = 33808
sql < config/migrations/0001_player_profile_up.sql
sql < config/migrations/0007_player_hero_profession_up.sql
sql < config/migrations/0008_account_characters_up.sql
sql < config/migrations/0008_account_characters_down.sql
sql -e "INSERT INTO player_account (display_name,idempotency_key) VALUES ('旧账号','old1'),('旧账号','old2'),('','old3'); INSERT INTO player_profile(player_id,player_name,hp,max_hp,mp,max_mp,attack,spell_power,defense,magic_resistance,crit_chance,crit_damage,move_speed,attack_speed,hero_id,profession_id,gender) VALUES(1,'旧账号',10,10,1,1,1,1,1,1,0,1,1,1,2,2,1)"
sql < config/migrations/0008_account_characters_up.sql
sql -e "INSERT INTO player_account (display_name,idempotency_key) VALUES ('新账号','empty4')"
sql < config/migrations/0008_account_characters_up.sql
test "$(sql -e 'SELECT COUNT(*) FROM account_character WHERE account_id=4')" = 0
test "$(sql -e 'SELECT COUNT(DISTINCT active_name) FROM account_character WHERE account_id=player_id AND slot_no=1')" = 3
test "$(sql -e 'SELECT hero_id FROM account_character WHERE player_id=1')" = 2
echo "PASS 0008 up/down, migration replay, duplicate legacy names and profile preservation"
export REDISCLI_AUTH="$rpass"
test "$(redis-cli -h 127.0.0.1 -p 36381 ping)" = PONG
redis-cli -p 36381 set mc:test:session:999:deleting 1 EX 60 >/dev/null
redis-cli -p 36381 --eval game/lua/session/kLuaAcquire.lua mc:test:session:999 | grep 'ERR_CHARACTER_DELETING'
timeout 75 "$d/integration/build/test/account_characters_integration" >"$d/it.log" 2>&1 || { grep -E "legacy login failed|Assertion|PASS" "$d/it.log" || true; exit 6; }
grep 'PASS' "$d/it.log"
test "$(sql -e 'SELECT COUNT(*) FROM account_character c JOIN player_profile p USING(player_id) WHERE c.player_id!=c.account_id AND p.hero_id=c.hero_id AND p.profession_id=c.profession_id')" = 6
if sql < config/migrations/0008_account_characters_down.sql 2>/dev/null; then echo "unsafe downgrade"; exit 7; fi
echo 'PASS profile verification and downgrade guard'
