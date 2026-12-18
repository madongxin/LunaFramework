# LunaFramework 200 机器人性能优化方案与协同协议设计

> 关联根因分析：[200bot_root_cause_analysis.md](file:///c:/Users/dongx/Desktop/LunaFramework/docs/performance/200bot_root_cause_analysis.md)
> 实施基线：`a31add5`（线上 9 进程正式集群当前运行版本）

---

## 一、实施路线总览（按 P0 / P1 优先级落地）

| 编号 | 模块与目标 | 核心方案 | 状态 |
| :--- | :--- | :--- | :--- |
| **P0-01** | AOI 近远距分层修复 | Gateway 经 `TcpReplySink` 观察回调从服务端权威回包（`EnterMapRsp`/`MoveRsp`/`FullStateSnapshotRsp`/`RespawnRsp`/`SwitchLineRsp`/`InteractPortalRsp`/`LeaveMapRsp`）维护 `AoiViewerPose`；支持代次/地图/序号防护、切线与重连隔离、`>=1m` 位移重分层与低开销分层指标。 | 已落地并单测验证 |
| **P0-04** | 单连接战斗消息丢包治理 | 消除水位倒挂：`MOVE(16KB) < 普通/战斗推送(24KB) < 紧急帧(32KB) < 控制帧(64KB)`；`WriteFrameOnConn` 对 `batchable` 战斗推送失败时先淘汰同连接缓冲中排队旧 MOVE 并单次重试；新增独立失败与补救指标。 | 已落地并单测验证 |
| **P0-02** | MOVE 预算窗口与重调度 | 以双桶连续平滑令牌桶（共享桶 + 独立 MOVE 保底桶，350ms 突发上限）替代 1000ms 整窗清零；控制帧跨秒连续记账消除 +36% 超支；按令牌补充速率精确计算 `wait_ms ∈ [50, 500]`；补充入槽年龄/等待时长/近远层写出间隔指标。 | 已落地并单测验证 |
| **P1-01/02** | 串行尾延迟与战斗输出解耦 | `PlayerSerialQueue` 默认分片由 `hc/2(2)` 扩至 `max(4, hc)`（支持 `LUNASERVER_PLAYER_SERIAL_SHARDS`）；引入有界按 `map_instance_id` 保序的 `OrderedPushQueue`/`CombatPushQueue` 解耦 `EmitCombatOutput` 的 Gateway bRPC 与 `MapMailbox`；可靠事件满队阻塞保序绝不丢弃，`GrantCombatLoot` 资产事务保持同步不变。 | 已落地并单测验证 |
| **P1-04** | 安全坐标持久化优化 | `LastSafePositionStore::Save` 在 `expected_version == 0` 路径采用单语句原子 `UPSERT + LAST_INSERT_ID(position_version+1)` 省去 50% SQL 往返；`GameLogicSafePosition` 改为相对上次已落库坐标计算累计位移并跳过 `<5cm` 静止重复写库，保留 2000ms 最小间隔与所有强制保存。 | 已落地并单测验证 |
| **P1-03** | AOI 发布队列参数调优 | 保持 `LUNASERVER_AOI_INGRESS_MERGE=1` 与 `LUNASERVER_AOI_EARLY_DRAIN=1` 不变，默认将纯 MOVE 等待窗由 `150ms` 降至 `40ms`、提前排空阈值由 `48` 批降至 `24` 批，支持 `LUNASERVER_AOI_LANE_HOLD_MS` / `LUNASERVER_AOI_EARLY_DRAIN_BATCHES` 动态回退。 | 已落地并单测验证 |
| **P1-06** | FirstFPS 压测端覆盖率治理 | 仅修改 `Assets/Luna/Runtime/LoadTest/`（不动正式玩法）：默认开启 `ExpandHunt`（110m→220m）、连续无目标时回返历史怪区锚点或出生点中心，并扩展 `CombatCsv` 首施法耗时/活跃怪数/移动间隔/权威误差列。 | 已落地并编译验证 |
| **P0-05** | 降低移动出口字节（协同方案） | 见下方第二节设计方案（需服务端与 Unity 客户端协同上线，当前未破坏现有协议兼容性）。 | 方案已设计待排期 |
| **P1-05** | 磁盘容量与日志治理 | 见下方第三节只读盘点与清理审批清单（严禁未经授权删除任何线上文件）。 | 盘点完成待审批 |

---

## 二、P0-05 专项设计：移动消息出口字节压缩（服务端 + Unity 客户端协同方案）

### 2.1 现有流量结构（基于 C 组 200 机器人实测）
- **应用层移动总占比约 80%**：其中 `AOI MOVE` 推送约占 42%，`MoveRsp` 回包约占 38%（均包 ~76B）。
- **物理限制**：整机公网限速 3 Mbps，`tc htb 1:10` 游戏类 `ceil = 2600 kbit`（325 KB/s），应用层预算 `2.4 Mbps`。在 200 人同图 5Hz 移动条件下，**仅控制回包与战斗/心跳就消耗约 1.87 Mbps（~1167 B/s/conn × 200）**，留给 `AOI MOVE` 的净物理通道仅约 0.5–0.7 Mbps。

### 2.2 零协议破坏的短期降流手段（可先通过配置验证）
1. **启用已有 `LUNASERVER_MOVE_COMPACT_REPLY=1`**：已有代码支持在 `MoveRsp` 成功时省略冗余文本消息，可在下一轮灰度压测评估实际省流幅度（约省 10–15% `MoveRsp` 字节）。
2. **配合 P0-01 + P0-02 生效**：远层实体（>32m）真正进入 1000ms 远层节流 + 令牌桶消除跨秒抢跑后，可显著削减无效远距 `MOVE` 推送与重传浪费（C 组重传占比 0.713%）。

### 2.3 服务端 + Unity 客户端协同协议压缩设计（待批准后实施）
> 严格遵守：不删除既有 protobuf 字段、不修改既有字段编号、保持旧客户端完全兼容。

1. **客户端能力协商（`ClientHelloReq` / 现有版本号位图）**：
   - 新增向后兼容能力位 `supports_compact_aoi_move`（默认 `false`）。旧客户端继续接收带 `player_name` / `hp` / `max_hp` 的完整 `EntitySnapshot`。
2. **`op=2 (MOVE)` 省略静态/未变化字段（需客户端配合）**：
   - 当前 `AoiMoveEvent` 为避免客户端将缺省 `hp=0` 渲染成死人，在每条 `op=2 MOVE` 重复携带 `player_name` + `hp` + `max_hp`（约 +14B/实体，占 52B 估算的 **27%**）。
   - 协同改造：
     - **Unity 端（`AoiModels.cs` / `WorldEntityView`）**：当收到 `op=2 MOVE` 且 `entity.player_name` 为空或 `entity.max_hp == 0` 时，**保留该实体 `ENTER` 时缓存的名字与当前血量**，不再覆盖为 `0/0`；血量变化统一由 `CombatDamagePush` / `ENTER` / `FullStateSnapshotRsp` 维护。
     - **服务端（`EntitySnapshotWriter`）**：仅对声明 `supports_compact_aoi_move=true` 的连接在 `op=2 MOVE` 中置空 `player_name`、`hp`、`max_hp`，单事件载荷可由 ~52B 降至 **~36–38B（节省约 28% MOVE 载荷）**。
3. **短窗口普通下行微合并（保持现有 `LUNASERVER_PUSH_BATCH_SMALL` 机制）**：
   - 配合 P0-02 平滑令牌桶将单帧事件数控制在合理批量，减少 66B/帧的以太网/IP/TCP 头部摊销占比（单事件帧头部占比 56%，6 事件帧头部占比仅 17%）。

---

## 三、P1-05 磁盘容量治理清单（待人工确认后再清理）

当前 `/` 分区 `40G` 使用率约 **90–91%**（剩余 `3.8 GB`）。以下为只读盘点出的主要可安全释放项（**本次未执行任何删除**）：

| 候选路径 | 估算占用 | 性质说明 | 建议处理 |
| :--- | :--- | :--- | :--- |
| `/root/project/linuxp.zip` | ~3.2 GB | 历史打包归档文件 | 确认已无需本地保留后移除或转存对象存储 |
| `/root/project/projects/LunaFramework/log/*.log.2026121*` | ~150–400 MB | 历史轮转日志（非当前在线进程打开） | 压缩归档（`gzip`）或按 7 天策略清理 |
| `/tmp/luna-*-a31-*` | ~80 MB | 历史 A/B/C 压测原始采样目录 | 原始 CSV 已同步本地后可清理 |
| `/root/project/projects/LunaFramework/build/test/*`（非核心测试二进制） | ~5.1 GB | Debug 符号体积大（单测二进制可达 168 MB） | 保留 5 个运行二进制及 `test_unit.sh` 所需目标，或定期清理闲置工具产物 |

> 如确认清理，建议优先处理 `/root/project/linuxp.zip` 与历史压缩日志，可一次性将磁盘使用率降至 **< 75%**。
