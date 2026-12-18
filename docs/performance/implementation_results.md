# LunaFramework 性能优化实施记录与验证报告

> **重要声明**：以下全部结论严格基于源码实现与确定性单元/编译验证结果。**在未获批准重启线上正式集群并重新执行 200 机器人压测前，不宣称已获得线上实测性能收益。**

---

## 一、独立 Commit 清单（远程 Linux `/root/project/projects/LunaFramework`，分支 `main`）

基线版本：`a31add538a994c14ff5af06cd5d8b723bcabbe62`（当前线上 9 进程仍运行该版本，未擅自重启或推送）。

| 序号 | Commit SHA | 对应任务 | Commit 摘要 | 改动统计 |
| :--- | :--- | :--- | :--- | :--- |
| 1 | `5d1a909` | **P0-01** | `Fix AOI V2 near/far layering via authoritative viewer pose updates` | 14 files, +697 / -18 |
| 2 | `ebfc03e` | **P0-04** | `Fix single-connection combat push watermark inversion and add MOVE eviction rescue` | 6 files, +81 / -3 |
| 3 | `d19f346` | **P0-02** | `Replace 1000ms MOVE tumbling window with smooth continuous token bucket` | 8 files, +414 / -8 |
| 4 | `a92e347` | **P1-01 / P1-02** | `Scale PlayerSerialQueue shards and decouple combat output via bounded ordered push queue` | 9 files, +514 / -14 |
| 5 | `e701f53` | **P1-02 测试稳定性** | `Make combat_push_queue_test Test1 queue capacity deterministic` | 1 file, +1 / -1 |
| 6 | `4515674` | **P1-04** | `Optimize safe position persistence with atomic upsert and persisted-distance dirty tracking` | 8 files, +99 / -4 |
| 7 | `a30ed1a` | **P1-03** | `Tune AOI publisher hold window and early drain threshold with env overrides` | 3 files, +44 / -11 |

**服务端累计代码变更（`a31add5..a30ed1a`）**：**38 files changed, +1849 insertions(+), -58 deletions(-)**。

---

## 二、修改文件清单

### 2.1 服务端新增文件
- `runtime/aoi/AoiViewerPose.h` — 观察者权威坐标状态机、代次/地图/序号防覆盖、32m 近远层分类及分层原子指标。
- `runtime/combat/OrderedPushQueue.h` — 通用有界、按地图保序 FIFO 异步输出队列（满队保护可靠事件、停服排空）。
- `game/logic/CombatPushQueue.h` — `GameLogic` 战斗输出异步队列单例封装。
- `test/aoi_viewer_layer_test.cpp` — P0-01 确定性单元测试。
- `test/aoi_token_bucket_test.cpp` — P0-02 虚拟时钟确定性单元测试。
- `test/combat_push_queue_test.cpp` — P1-02 FIFO 保序、背压与可靠事件保护单元测试。

### 2.2 服务端修改文件
- **Gateway / TCP / AOI**：`tcp/TcpConnection.h`, `tcp/TcpConnection.cpp`, `base/SendPressure.h`, `base/NearMoveStats.h`, `runtime/aoi/AoiMoveCoalesceLedger.h`, `runtime/aoi/AoiEgressBudget.cpp`, `runtime/aoi/AoiEvidencePrometheus.cpp`, `runtime/aoi/AoiPublishQueue.h`, `runtime/dispatch/TcpReplySink.h`, `runtime/dispatch/TcpReplySink.cpp`, `game/gateway/tcp/GatewayMoveSlot.h`, `game/gateway/tcp/GameTcpGatewayInternal.h`, `game/gateway/tcp/GameTcpGatewayInternal.cpp`, `game/gateway/tcp/GameTcpGatewayOnMessage.cpp`, `game/gateway/tcp/GameTcpGatewaySend.cpp`
- **GameLogic / GameDB / Metrics**：`game/logic/GameLogic.h`, `game/logic/GameLogicCombat.cpp`, `game/logic/GameLogicSafePosition.cpp`, `game/logic/SafePositionThrottle.h`, `game/logic/GameLogicAoiPublisher.cpp`, `game/logic/rpc/GameLogicBrpcServer.cpp`, `db/stores/LastSafePositionStore.cpp`, `runtime/metrics/CombatMetrics.h`, `runtime/metrics/SafeWriteMetrics.h`, `runtime/metrics/OpsMetrics.cpp`, `runtime/metrics/OpsMetricsAoi.cpp`
- **构建与测试门禁**：`test/CMakeLists.txt`, `scripts/test_unit.sh`, `test/data/ops_metrics_prometheus_keys.txt`, `test/reactor_integration_test.cpp`, `test/safe_position_throttle_test.cpp`, `test/map_runtime_aoi_test.cpp`

### 2.3 Windows 客户端压测端（`C:\Users\dongx\FirstFPS`，仅 `LoadTest/`）
> 修改前已完整备份至 `scratch/firstfps_backup/`；因仓库已有用户未提交修改，未混交提交，并已额外导出纯增量补丁 `scratch/p1_06_firstfps_loadtest.patch`。
- `Assets/Luna/Runtime/LoadTest/BotPushTracker.cs`（+48 / -3）：记录历史怪物/战斗坐标锚点（上限 16）及 `KnownAliveMonsterCount`。
- `Assets/Luna/Runtime/LoadTest/BotMovementMetrics.cs`（+9 / -0）：导出单机器人写出间隔均值与权威坐标误差均值/峰值。
- `Assets/Luna/Runtime/LoadTest/LoadTestBot.cs`（+83 / -19）：默认开启 `ExpandHunt`（110m→220m）、连续无目标时回返怪区锚点或出生点中心、记录首施法耗时并扩展 `CombatCsv`。

---

## 三、每一步强制验证结果

每一笔服务端 commit 提交前均严格按顺序串行执行并通过全部门禁：

1. **反向依赖门禁**：`python3 scripts/check_include_direction.py` → 全部 `new_disallowed_includes 0`。
2. **串行构建门禁**：`LUNASERVER_JOBS=1 ./scripts/build.sh Debug` → 全部 `exit 0`（无并行 OOM，当前剩余磁盘 3.8 GB）。
3. **全量单元测试门禁**：`./scripts/test_unit.sh` → 全部 `test_unit.sh PASS`，包含：
   - `aoi_viewer_layer_test` PASS（覆盖未知坐标兼容、进图初始化、32m 边界、观察者移动重分类、实体跨界、切线清旧图、重连新代次隔离、旧 `state_seq` 拦截、`LeaveMap` 清理与 `AppendSilence` 远层样本）。
   - `reactor_integration_test` PASS（覆盖 MOVE 16KB < 普通战斗推送 24KB < 紧急帧 32KB 水位层次与有界拒发）。
   - `egress_enforce_test` PASS（TestA..TestG 全过，其中 `TestG_ScaleInterval` 最大发送间隔由 800ms 降至 600ms）+ `aoi_token_bucket_test` PASS（60s 预算守恒、350ms 突发封顶、跨秒控制帧无超支、精确 `wait_ms <= 500ms`、近远层公平轮转）。
   - `combat_push_queue_test` 连续 50 次压跑 PASS（200 批同图 FIFO 保序、满队非可靠有界丢弃、可靠批次阻塞保序零丢失、`Stop()` 排空）。
   - `safe_position_throttle_test` PASS（相对上次落库坐标的静止跳过、切图必标脏、累计位移判定与 2000ms 最小间隔）。
   - `map_runtime_aoi_test` PASS（兼容默认 48 批阈值及新 24 批提前排空阈值，ENTER/LEAVE 立即绕过等待）。
   - `ops_metrics_golden_test` PASS（黄金指标键全量对齐）。
4. **客户端压测端独立编译**：`dotnet build Luna.Runtime.csproj --no-restore -p:FrameworkPathOverride=.../4.7.1-api` → **0 errors, exit 0**。

---

## 四、行为兼容性与架构硬约束核验

- **拓扑与登录会话**：9 进程拓扑、Auth/Session 同进程分协议、登录四步链、断线宽限期、`generation`/`fence_token` 防回写均零改动。
- **数据一致性**：`GrantCombatLoot` 资产事务、`EconomyLedger` 幂等、Outbox 事务、`UNKNOWN_RESULT` 语义、战斗伤害公式与玩法参数均零改动；安全坐标普通移动最小保存间隔仍为 `2000ms`，所有进图/离图/登出/停服强制保存均保留。
- **AOI 与可靠消息顺序**：`ENTER`/`MOVE`/`LEAVE` 生命周期、`state_seq` 防复活、不持地图锁做网络 IO、可靠事件零丢弃均严格保持；`CombatPushQueue` 按 `map_instance_id` 同车道串行，保持同图战斗事件相对顺序。
- **出口总预算与限速**：公网带宽、tc 限速（2.6 Mbps）、应用层预算（2.4 Mbps）均未改动。

---

## 五、尚未解决的物理瓶颈与后续建议

1. **公网 2.6 Mbps 硬带宽上限（P0-03 / P0-05）**：
   - 在 200 人同图 5Hz 移动场景下，仅 `MoveRsp` + 战斗 + 心跳即占 ~1.87 Mbps；本轮通过 P0-01（开启远层节流）与 P0-02（消除跨秒 +36% 超支与突发抖动）可显著缓解 `htb 1:10` 队列积压与 TCP 重传，但若要将总出口稳定压到 `<= 2.3 Mbps` 且保留更宽裕的近距移动帧率，下一步仍建议评估启用 `LUNASERVER_MOVE_COMPACT_REPLY=1` 并推进 [optimization_plan.md](file:///c:/Users/dongx/Desktop/LunaFramework/docs/performance/optimization_plan.md) 中的 P0-05 协同压缩方案。
2. **磁盘使用率 90–91%（P1-05）**：
   - 当前因遵守只读约束未清理任何文件，建议审批后优先清理 `/root/project/linuxp.zip` 与历史归档日志，使磁盘使用率降至 `< 75%`。
3. **单地图单 `MapMailbox` 物理上限**：
   - P1-02 已将 `MapMailbox` 中 97% 的战斗 bRPC 阻塞移除，单次施法持锁/占箱时间预计从 ~4.1ms 降至 <0.1ms；若未来单分线突破 400+ 人，再视实测决定是否引入分线负载均衡（当前不实施 P2 动态分片）。

---

## 六、风险与回滚方案

每一步均为单一职责独立 commit，支持按需精准 `git revert <sha>` 回滚，且关键运行参数支持环境变量即时回退（无需重编）：
- **P1-03 回退**：设置 `LUNASERVER_AOI_LANE_HOLD_MS=150`、`LUNASERVER_AOI_EARLY_DRAIN_BATCHES=48` 即恢复原攒批行为。
- **P1-01 / P1-02 调优或回退**：`LUNASERVER_PLAYER_SERIAL_SHARDS=2` 恢复原分片数；如需回退异步战斗队列直接 `git revert a92e347 e701f53`。
- **P1-06 压测端回退**：设置 `LUNA_LOADTEST_EXPAND_HUNT=0` 关闭扩搜与怪区回返；或从 `scratch/firstfps_backup/` 还原 3 个 `.cs` 文件。
- **完整回滚至上线基线**：在获得确认后基于 `a31add5` 重新构建并按 `stop_formal.sh` → `start_formal.sh` 滚动恢复。

---

## 七、下一轮 200 机器人压测与部署建议

1. **生产部署配置**：当前 C 组环境变量（`LUNASERVER_AOI_V2_LAYERS=1`、`LUNASERVER_EGRESS_ENFORCE=1`、`LUNASERVER_AOI_INGRESS_MERGE=1`、`LUNASERVER_AOI_EARLY_DRAIN=1`、`LUNASERVER_MONSTER_BUFF_SCOPE=1`）**无需新增或调整开关即可直接验证本轮全部优化**；建议保持现有 C 组环境变量不变，以便与历史 C 组基线严格 apples-to-apples 对比。
2. **下一轮压测重点观测指标**：
   - 确认 `lunaserver_aoi_layer_classify_total{result="far"} > 0` 且远层 P99 有效采样由 `0/38` 恢复为 `38/38`。
   - 对比 `近距待发 P99`（基线 828ms）、`AOI 最老批平均年龄`（基线 50.84ms）、`串行等待 >20ms 比例`（基线 3.293%）、`游戏队列丢包率`（基线 1.699%）、`TCP 重传比例`（基线 0.713%）、`战斗推送失败`（历史 18 次）及 `安全坐标 SQL QPS`（基线 ~70/s）。
   - 核对 FirstFPS `combat-bots-*.csv` 中施法机器人比例（基线 ~75%）与 `first_cast_ms` / `hotspot_roam_steps`。
