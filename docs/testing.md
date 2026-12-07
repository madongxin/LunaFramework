# 怎么跑测试

会连 Redis 或 MySQL 的集成入口必须使用隔离端口和库名。变量、禁止值，以及 `deploy/compose.test-isolation.yml` 的启动方式写在 `docs/unfreeze/testing_env.md`。未设置这些变量，或仍指向 `3306`、`6379`、库名 `lunaserver` / `metrics` 时，`scripts/test_integration.sh` 直接失败。

`ctest` 是统一入口。`scripts/test_unit.sh` 还在，用法没变：失败就停，并且会做协议导出的 hash 和 manifest 检查。

在 `build/` 目录里执行。标签是在根 `CMakeLists.txt` 里加的。

## 分组

| 命令 | 跑什么 |
|------|--------|
| `ctest -L unit` | 不连 Redis、MySQL 或整套集群的用例。名字里带 `aoi` 的用例同时有 `unit` 和 `aoi` |
| `ctest -L aoi` | 名字里带 `aoi` 的用例 |
| `ctest -L integration` | 会连 Redis 或 MySQL 的用例。不在 `ctest -L unit` 里 |
| `ctest -L known_failure` | 当前为空：`map_runtime_aoi_test` 已对齐测试时钟并移除 `known_failure` 标签 |
| `ctest -LE known_failure` | 运行全量单元测试与集成测试（集成测试需先配置隔离环境变量） |
| `ctest -N` | 只列出用例，不跑 |

`protocol_compat_test` 在 ctest 里会先跑 `scripts/export_unity_protocol.sh`，再把 `docs/protocol/published/v1/game.desc` 和刚导出的 `game.desc` 传给二进制。这和 `test_unit.sh` 传给这个二进制的两个参数一样。脚本里另外做的两次导出 hash 对比和 manifest 字段检查，仍然只在 `test_unit.sh` 里。

所有测试目标现已统一复用静态库 `lunaserver_core`，避免拆分源文件后漏链与重复编译。`map_runtime_aoi_test`、`aoi_client_model_test`、`world_snapshot_test`（`AoiLane` 静态析构 RAII 回收）和 `mail_claim_integration_test`（对齐正式 `player_asset_bag` / `mail_operation_log`）均已修复。
