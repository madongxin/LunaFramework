# 第三批阶段 C 覆盖缺口

数字来自 `gcov -b`，一次测试一份 gcda，没有合成一个百分比。明细在 `docs/archive/refactor_logs/unfreeze3_stageC/coverage.txt`。阶段 A 的 `SessionStore` 和 `AsyncMysqlGameDbRepository` 没有 gcda。

## 已经有测试、这次跑通了

这些路径上一阶段列在要补的缺口里。测试原先就在，只是链不上 `gameproto::ErrorCodeRetryable`。补上 `PublicError.cpp` 以及它用到的 `OpsMetrics.cpp`、`ProtoFraming.cpp`、`AoiEvidence.cpp` 之后，退出码都是 0。

| 路径 | 现有测试 |
|------|----------|
| Session 顶号，fence / generation 递增 | `session_store_test` |
| 宽限到期清扫，占位一起放掉 | `session_store_test` 的 `ExpireDueDisconnected` |
| 没有 gateway claim 的 ONLINE 清扫 | `session_store_test` 的 `ExpireOnlineMissingGatewayClaim` |
| 宽限过期和重连抢同一条会话 | `session_grace_cas_test` |
| Reconnect Prepare 失败后 Abort，旧 ticket 还在 | `reconnect_transaction_test` |
| Placement lease 过期、软续租、epoch 递增、Migrate | `placement_store_test` |
| 空线回收 | `map_dungeon_test` 的 `CloseIdleInstances` |
| MapRuntime Disconnect / 长路点整段接受（不少于 8 米） | `map_runtime_aoi_test` |
| MapRuntime Reconnect | `aoi200_subscription_test` 的 AOI200-11 |
| LEAVE 补发、退避、五种丢弃原因 | `leave_pending_audit_test` |

`map_runtime_aoi_test` 仍失败在 `AOI position walks toward the destination`。那是阶段 B 记下的时钟问题，不是这次新发现的缺陷。

## 这次新写的

`AcquireSessionStatus` 和 `CheckOnline` 之前没有测试调用。

- `player_id == 0` 时 `AcquireSessionStatus` 不 ok，`public_code` 是 `INVALID_ARG`，`retryable` 为 false，`StatusCode` 是 `kInternal`，`module` 是 `session`。`INVALID_ARG` 不在 `ERR_*` 映射表里，所以落到 `kInternal`。
- 会话 `ONLINE` 时 `CheckOnline` 的 `online` 为 true，消息是 `online`。
- `MarkDisconnected` 之后人还在宽限里，`CheckOnline` 的 `online` 为 false，消息是 `offline`。宽限不是在线。

## 仍没有单独的 gcda 或这次没补

| 项 | 原因 |
|----|------|
| `BeginPlayerTransfer` | `player_transfer_test` 仍然编译失败，`game::LoginReq` 等类型不完整。链接行已经加上 `PublicError.cpp`，类型问题还在 |
| `FriendStore::Apply` / `Accept` 的回滚和部分失败 | 不在这阶段约定要新写的名单里。`friend_store_test` 的数字和阶段 A 相同 |
| `DoClaimMail` | `AsyncMysqlGameDbRepository` 这次仍没有 gcda。没有新写邮件测试 |
| PlacementStore 其余 Lua 分支 | `placement_store_test` 仍是行 24.03%（1082）、分支 23.59%（2730），和阶段 A 相同 |

## 和阶段 A 同一条测试的数字

同一份测试、同一份 gcda，没有下降。

| 文件 | 测试 | 阶段 A | 阶段 C |
|------|------|--------|--------|
| `SessionStore.cpp` | 没有跑起来 | 没有 gcda | `session_store_test` 行 49.18%（1832），分支 51.83%（4534） |
| `SessionStore.cpp` | `session_grace_cas_test` | 没有 gcda | 行 21.40%，分支 22.45% |
| `SessionStore.cpp` | `reconnect_transaction_test` | 没有 gcda | 行 18.94%，分支 18.44% |
| `PlacementStore.cpp` | `placement_store_test` | 行 24.03%，分支 23.59% | 相同 |
| `FriendStore.cpp` | `friend_store_test` | 行 55.79%，分支 62.64% | 相同 |
| `MapRuntime.cpp` | `map_runtime_aoi_test` | 行 47.78%，分支 50.82% | 相同 |
| `MapRuntimeMove.cpp` | `map_runtime_aoi_test` | 行 88.18%，分支 89.05% | 相同 |
| `MapRuntimePresent.cpp` | `map_runtime_aoi_test` | 行 77.42%，分支 79.26% | 相同 |
| `MapRuntimeAoiPending.cpp` | `map_runtime_aoi_test` | 行 55.20%，分支 61.71% | 相同 |

`leave_pending_audit_test` 和 `aoi200_subscription_test` 阶段 A 没有收进这 9 个目标的覆盖率。这次单独的数字在 `coverage.txt`，不拿来和阶段 A 的单文件百分比相减。

## 疑似缺陷

没有新增。
