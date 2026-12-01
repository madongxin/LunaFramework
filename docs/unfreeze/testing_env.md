# 集成测试隔离环境

集成测试默认不再连接本机或正式实例上的 `3306`、`6379`，也不使用库名 `lunaserver` 或 `metrics`，Redis 前缀也不使用 `lunaserver:dev:`、`lunaserver:prod:`。

`scripts/test_integration.sh`、`scripts/test_migrate_db.sh`、`scripts/test_placement.sh`、`scripts/test_push_reconnect.sh` 会先 source `scripts/test_isolation_env.sh`。变量没设齐，或端口、库名、前缀落在上面这些值上，脚本直接失败。测试二进制在 `main` 里做同样的检查。

正式进程不要设置 `LUNASERVER_TEST_*`。`config/redis.cnf.example`、`config/mysql.cnf.example` 和 `scripts/start_formal.sh` 仍按原来的地址工作。`scripts/migrate_db.sh` 只有在 `LUNASERVER_TEST_ISOLATION=1` 时才拒绝 `3306` / `lunaserver` / `metrics`；正式启动调用它时仍读 `config/mysql.cnf`。

演练脚本（例如 `kill_*`、`map_lease_drill`）对着已经拉起的集群，不走这套门禁。

## 要设置的变量

| 变量 | 约定 |
|------|------|
| `LUNASERVER_TEST_REDIS_HOST` | 隔离 Redis 的主机，一般是 `127.0.0.1` |
| `LUNASERVER_TEST_REDIS_PORT` | 不能是 `6379`。本仓库示例用 `16379` |
| `LUNASERVER_TEST_REDIS_PASSWORD` | 必须设置。没有密码就设成空字符串 |
| `LUNASERVER_TEST_REDIS_PREFIX` | 不能是 `lunaserver:dev:` 或 `lunaserver:prod:`。示例用 `luna:itest:` |
| `LUNASERVER_TEST_MYSQL_HOST` | 隔离 MySQL 的主机 |
| `LUNASERVER_TEST_MYSQL_PORT` | 不能是 `3306`。示例用 `13306` |
| `LUNASERVER_TEST_MYSQL_USER` | 隔离库的账号 |
| `LUNASERVER_TEST_MYSQL_PASSWORD` | 必须设置 |
| `LUNASERVER_TEST_MYSQL_DB` | 不能是 `lunaserver` 或 `metrics`。示例用 `luna_itest` |

脚本会在 `run/test-isolation/` 写下只给这次测试读的 `redis.cnf` 和 `mysql.cnf`，并通过 `LUNASERVER_TEST_REDIS_CNF`、`LUNASERVER_TEST_MYSQL_CNF` 交给进程。不会改 `config/redis.cnf` 或 `config/mysql.cnf`。

## 启动隔离依赖

```bash
docker compose -f deploy/compose.test-isolation.yml up -d
export LUNASERVER_TEST_REDIS_HOST=127.0.0.1
export LUNASERVER_TEST_REDIS_PORT=16379
export LUNASERVER_TEST_REDIS_PASSWORD=
export LUNASERVER_TEST_REDIS_PREFIX=luna:itest:
export LUNASERVER_TEST_MYSQL_HOST=127.0.0.1
export LUNASERVER_TEST_MYSQL_PORT=13306
export LUNASERVER_TEST_MYSQL_USER=root
export LUNASERVER_TEST_MYSQL_PASSWORD=luna_itest
export LUNASERVER_TEST_MYSQL_DB=luna_itest
./scripts/test_integration.sh
```

容器里面 MySQL 仍听 `3306`、Redis 仍听 `6379`，映射到主机的是 `13306` 和 `16379`。测试进程只连主机上的这两个端口。

不要对未确认的实例执行 `FLUSHALL`、`FLUSHDB`，也不要删除名为 `lunaserver` 或 `metrics` 的库。`test_migrate_db.sh` 只创建并删除 `luna_migtest_<pid>`。

## 还没在这台机器上实跑

写这份说明时，没有启动上面的隔离容器，也没有跑 `scripts/test_integration.sh` 的用例本体。门禁本身用未设置变量、端口 `6379`、库名 `lunaserver`、前缀 `lunaserver:dev:` 各试过一次，都会失败。
