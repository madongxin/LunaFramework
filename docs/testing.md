# 怎么跑测试

`ctest` 是统一入口。`scripts/test_unit.sh` 还在，用法没变：失败就停，并且会做协议导出的 hash 和 manifest 检查。

在 `build/` 目录里执行。标签是在根 `CMakeLists.txt` 里加的。

## 分组

| 命令 | 跑什么 |
|------|--------|
| `ctest -L unit` | 不连 Redis、MySQL 或整套集群的用例。名字里带 `aoi` 的用例同时有 `unit` 和 `aoi` |
| `ctest -L aoi` | 名字里带 `aoi` 的用例 |
| `ctest -L integration` | 会连 Redis 或 MySQL 的用例。不在 `ctest -L unit` 里 |
| `ctest -L known_failure` | 五个基线失败。没有修，退出码和 FAIL 行应与 `docs/refactor_logs/final2_baseline/` 一致 |
| `ctest -LE known_failure` | 除掉这五个。链接失败、或当时环境不满足的用例仍会失败，名单写在 `REFACTOR_NOTES.md` |
| `ctest -N` | 只列出用例，不跑 |

`protocol_compat_test` 在 ctest 里会先跑 `scripts/export_unity_protocol.sh`，再把 `docs/protocol/published/v1/game.desc` 和刚导出的 `game.desc` 传给二进制。这和 `test_unit.sh` 传给这个二进制的两个参数一样。脚本里另外做的两次导出 hash 对比和 manifest 字段检查，仍然只在 `test_unit.sh` 里。

五个基线失败：

- `map_runtime_aoi_test`
- `leave_pending_audit_test`
- `aoi200_subscription_test`
- `auth_session_boundary_test`
- `phase2_transfer_snapshot_test`

另有三个用例在整理前即失败，见 `REFACTOR_NOTES.md` 验证补充。

`leave_pending_audit_test` 只标了 `unit` 和 `known_failure`。它是不是也算 AOI，记在待确认里。
