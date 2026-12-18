# LunaFramework 200 机器人战斗压测根因分析与优化治理方案

> 证据标签约定：
> - **【源码确认】**：直接经由当前 HEAD 源码文件、函数与行号核实。
> - **【运行时实测】**：直接经由远程 Linux 服务器在线进程、`/api/version`、`tc`、`ss`、`/tmp/luna-{A,B200,C200}-a31-*` 原始采样、`output/a31add5-*.csv`、`FirstFPS/Logs/*20261218*` 实测数据核实。
> - **【离线复现】**：可由确定性单元测试或离线回放直接复现。
> - **【待验证假设】**：基于现有数据与代码推理但尚未通过专项实验/压测证实，绝不作为已确认 Bug 处理。
> - **【优化建议】**：拟议改动方向，涉及线上行为变化项须经人工确认后方可进入第二阶段实施。

---

## 一、环境、源码版本与线上运行核实

### 1.1 源码与运行版本（【运行时实测】）
- **远程 Linux 仓库**（`124.222.244.169:/root/project/projects/LunaFramework`）：分支 `main`，HEAD = `a31add538a994c14ff5af06cd5d8b723bcabbe62`，跟踪文件工作区干净（仅未跟踪 `Testing/` 与 `log/*.log.*`）。
- **本地 Windows 仓库**（`C:\Users\dongx\Desktop\LunaFramework`）：HEAD = `a31add5`（与远端一致）。
- **线上 9 个正式进程**（通过 `127.0.0.1:8080/8082/8090/8091/8092/8093/8094/8095/8096/api/version` 逐一核实，启动时间 `Dec 18 12:48:39–40`）：
  - `gateway-8080`（TCP `:8081`，Push `:8181`）、`gateway-8082`（TCP `:8083`，Push `:8183`）
  - `gamelogic-8090`（`:8201`）、`gamelogic-8091`（`:8202`）
  - `globalservice-8092`（`:8301`）
  - `session-8093`（`:8401`）、`session-8096`（`:8402`）
  - `gamedb-8094`（`:8501`）、`gamedb-8095`（`:8502`）
  - 9 个进程 `git_sha` **全部为 `a31add538a994c14ff5af06cd5d8b723bcabbe62`**，`build_time = Dec 18 2026 11:09:44`。

### 1.2 线上环境变量核实（【运行时实测】via `/proc/<pid>/environ`）
确认当前运行确为 **C 组配置**：
- **开启（`=1`）**：`LUNASERVER_FORMAL`, `LUNASERVER_MONSTER_BUFF_SCOPE`, `LUNASERVER_AOI_INGRESS_MERGE`, `LUNASERVER_AOI_EARLY_DRAIN`, `LUNASERVER_AOI_FAR_TURN`, `LUNASERVER_AOI_NEAR_PRIORITY`, `LUNASERVER_AOI_EXTRAPOLATE`, `LUNASERVER_AOI_V2_LAYERS`, `LUNASERVER_EGRESS_ENFORCE`, `LUNASERVER_LOG_JSON`
- **关闭（`=0`）**：`LUNASERVER_MOVE_COMPACT_REPLY`, `LUNASERVER_COMBAT_BATCH_PUSH`, `LUNASERVER_PUSH_BATCH_SMALL`, `LUNASERVER_MOVE_BEFORE_COMBAT`, `LUNASERVER_MOVE_TRACE`
- **关键配额参数**：`LUNASERVER_EGRESS_BUDGET_MBPS=2.4`, `LUNASERVER_EGRESS_SHARED_CLASS_KBIT=2600`, `LUNASERVER_GATEWAY_INSTANCES=2`, `LUNASERVER_NEAR_QUOTA_PERCENT=75`, `LUNASERVER_AOI_V2_FAR_INTERVAL_MS=1000`（未显式设置的默认值：`HEADROOM=85%`, `RETRANS_RESERVE=5%`, `MOVE_FLOOR=20%`, `NEAR_METERS=32`）。

### 1.3 宿主机资源与网络限速核实（【运行时实测】）
- **CPU/内存**：4 vCPU（CentOS 7 `3.10.0-1160.119.1.el7.x86_64`），总内存 `3693 MiB`，当前可用 `2210 MiB`（C 组压测最低 `~2160 MiB`），Swap `0`。
- **磁盘**：`/` 总容量 `40G`，已用 `33G`（**88%**），可用 `4.8G`；`scripts/log_capacity.py` 报告 `used_percent = 87.31%`, `warning = true`。
- **网卡队列（`tc -s qdisc/class show dev eth0`）**：`htb 1:` 下分三类 + `fq_codel`（`target 5.0ms interval 100.0ms`）：
  - `1:10`（游戏类，prio 2）：`rate 2200Kbit ceil 2600Kbit burst 16Kb cburst 16Kb`
  - `1:20`（默认/内网，prio 0）：`rate 100Mbit ceil 1Gbit`
  - `1:30`（SSH/管理，prio 1）：`rate 400Kbit ceil 500Kbit`

### 1.4 物理上限与核心全局发现（【运行时实测】+【源码确认】）
在对 A/B/C 三组 `/tmp/luna-{A,B200,C200}-a31-*` 原始数据核算后，发现本轮全部移动卡顿、高 P99、队列丢包和重传背后存在**三条相互耦合的结构性根因**：
1. **AOI V2 近远分层完全失效（P0-01）**：观察者坐标 `viewer_known` 永远为 `false`，导致所有远距实体全被判为近层（`far` 样本 `0/114`）。
2. **1000ms 固定翻滚窗口 + 窗口重置清零 `control_bytes_` 导致“双重失真”（P0-02 + P0-03）**：
   - 一方面，每连接每 1000ms 预算在窗口前 0–200ms 用尽后直接休眠至窗口末尾（`wait_ms = 1000 - elapsed`），制造了 `~830ms` 近层 P99 与 `~900ms` 最老待发年龄；
   - 另一方面，窗口翻滚把 `control_bytes_` 清零后，MOVE 抢先在 `t=0` 消费 `~614 B/s/conn`，随后不受限的控制帧（`move_reply` `751 B/s` + `reply` `303 B/s` + `enter/leave` `113 B/s` = `1167 B/s/conn`）叠加进来，使**双网关估算线上总流量高达 `2.81 Mbps`**，持续击穿 `2.600 Mbps` `htb 1:10` 限速上限！
3. **小包头开销吞噬 40% 出口带宽（P0-03 + P0-05）**：
   - A 组 `htb 1:10` 180 秒共发 `58.62 MB` / `358,974` 包，**平均线包长仅 `163.3 B`**，其中 `66 B`（L2+IP+TCP+TS）占 **40.4%**（约 **`1.05 Mbps`** 纯协议头）；
   - 单 `MoveRsp`（76B 载荷 + 66B 头 = `142B`）180 秒消耗 **`27.11 MB`（`1.205 Mbps`，占满整个游戏出口上限的 46.3%）**。

---

## 二、P0 问题逐项根因分析与方案

---

### P0-01：AOI 近远距分层完全失效（最高优先级）

#### 1. 源码路径、符号与行号（【源码确认】）
- `game/gateway/tcp/GatewayMoveSlot.h:35-37`：`MoveCoalesceSlot::viewer_known = false`, `viewer_x = 0`, `viewer_z = 0`
- `game/gateway/tcp/GameTcpGatewayInternal.cpp:190-207`：`MoveLayer(MoveCoalesceSlot *slot, uint64_t viewer, const game::AoiEvent &ev)`
- `game/gateway/tcp/GameTcpGatewayInternal.cpp:393`：`OfferCoalescedMove()` 调用 `slot->ledger.Offer(id, ..., MoveLayer(slot.get(), viewer, ev))`
- `runtime/aoi/AoiMoveCoalesceLedger.h:131-148, 389-401`：`Offer()` 记录 `ent.layer`；`AppendSilence()` 仅将 `layer == 0` 写入 `far` 向量
- `runtime/metrics/OpsMetricsRuntime.cpp:60-99`：`AppendSilenceSamples()` 当 `far.empty()` 时直接返回，不输出 `lunaserver_aoi_move_silence_far_*`
- `runtime/map/MapRuntimeMove.cpp:412-439`、`runtime/map/MapRuntimeInterest.cpp:126`、`runtime/map/MapRuntimeSync.cpp:37, 172, 193, 341`：全部 AOI 广播路径排除观察者自身
- `runtime/dispatch/TcpReplySink.cpp:234-312`：所有服务端权威回包（`EnterMapRsp` / `MoveRsp` / `FullStateSnapshotRsp` / `RespawnRsp`）均经此发往客户端连接
- `game/gateway/tcp/GameTcpGatewayOnMessage.cpp:173-181`：`EnterMap` / `SwitchLine` / `InteractPortal` 编排回调调用 `ApplyRoute()` 并 `sink->SendFrame(out)`
- `game/gateway/tcp/GameTcpGatewayInternal.cpp:487-508`：`ForgetBind()` / `MarkAuthoritativeLogout()` 调 `EraseMoveSlot(conn_id)`

#### 2. 完整调用链（【源码确认】）
```
GameLogic::HandleMove / MapRuntime::Move / AdvancePresented
  → MapRuntime::PublishMoveAoiEvents / RefreshViewers / SyncPresentedPose / SyncSubjectUnified
    [全路径均满足 viewer_id != subject.player_id，绝不向观察者本人发出 op=2 自身 MOVE]
  → GameLogic::EmitAoi → GameLogicAoiPublisher::PublishAoiBatch
  → GameLogicPush::PushGrouped → GatewayPushServiceImpl::PushBatch
  → GatewayConnRegistry::Bind::send_frame (SendCoalescedOrNow)
  → OfferCoalescedMove (GameTcpGatewayInternal.cpp:347)
    → MoveLayer(slot, viewer, ev) (GameTcpGatewayInternal.cpp:190)
      - 第 192 行: if (viewer != 0 && ent.player_id() == viewer) → 永远为 false!
      - 第 199 行: if (AoiV2Layers() && viewer != 0 && slot->viewer_known && ent.has_position())
                   → 因 slot->viewer_known 恒为 false，永远不进入!
      - 第 206 行: return 1; (所有实体全部被归为近层 layer=1)
  → slot->ledger.Offer(..., layer=1)
  → Prometheus 采集 SampleMoveSilence → ledger.AppendSilence → far 恒为空 → 指标缺失 0/114
```

#### 3. 现有监控数据（【运行时实测】）
- A/B/C 三组 114 次 Gateway 指标采样：`lunaserver_aoi_move_silence_far_p99_ms` 有效采样均为 **`0/38`**（总计 `0/114`）。
- 同期 Unity 观察客户端日志 `FirstFPS/Logs/aoi-stall-20261218-{120758,122130,125707}.jsonl`：
  - A 组可见 `>32m` 远距实体 **19 个**（最远 `262.9m`，距离 P50 `39.9m`）；
  - B 组可见 `>32m` 远距实体 **21 个**（最远 `56.1m`，P90 `43.4m`）；
  - C 组可见 `>32m` 远距实体 **21 个**（最远 `59.9m`，P90 `44.5m`）。
- 进一步排查：全代码库 grep `viewer_known` / `viewer_x` / `viewer_z`，**唯一写入点仅在 `GameTcpGatewayInternal.cpp:193-195`**，登录、进图、移动、重连、切线、快照、复活全流程均未写入观察者坐标。

#### 4. 已确认根因 vs 未确认假设
- **【源码确认】+【运行时实测】已确认根因**：`MoveLayer()` 依赖接收“观察者自身 AOI MOVE 事件”来初始化 `viewer_known/viewer_x/viewer_z`，但 `MapRuntime` 所有 AOI 广播路径（`MapRuntimeSync.cpp:37,172,193,341`、`MapRuntimeInterest.cpp:126`、`MapRuntimeMove.cpp:416`）都按设计排除了观察者自身。因此 `viewer_known` 在整个连接生命周期内恒为 `false`，导致 `AoiV2Layers` 分层逻辑、75%/25% 近远配额、`FarHardSilenceMs`、慢连接远层降频在 Gateway 侧**全部失效**。
- **【源码确认】排除采样时机假象**：`AppendSilence()` 读取 `slot->ledger.entities_` 中 `layer == 0` 的待发实体；既然 `Offer()` 从未传入 `layer == 0`，远层指标缺失绝非采样时机导致。
- **【待验证假设】**：修复分层后，在 200 机器人 1002 地图分布下，有多少比例的 AOI 实体会落入 `>32m` 远层，以及对近层 P99 实际改善幅度需待实测验证。

#### 5. 复现条件（【离线复现】）
构造一个连接绑定 `viewer = 1001`，开启 `LUNASERVER_AOI_V2_LAYERS=1`，向 `OfferCoalescedMove` 投递另一实体 `player_id = 1002`（坐标距 `1001` 为 50m），可见 `AppendSilence` 中 `near.size() == 1`、`far.size() == 0`。

#### 6. 修改方案（【优化建议】）
**核心原则**：仅使用**服务端权威回包**在 Gateway 维护观察者坐标，绝不信任客户端未经校验的请求坐标。
1. **在 `MoveCoalesceSlot` 增加版本与地图隔离字段**：
   - `uint64_t viewer_map_instance_id = 0`、`uint64_t viewer_state_seq = 0`、`uint64_t viewer_generation = 0`、`uint64_t viewer_route_version = 0`（用于防止旧异步回包/旧地图/旧连接覆盖新坐标）。
   - 提供纯函数 `UpdateViewerPoseLocked(...)` 与 `ClearViewerPoseLocked(...)`（可在单测中直接验证）。
2. **权威坐标更新来源（均在 Gateway 收到服务端权威 `GameResponse` 时更新）**：
   - 统一挂载在 `TcpReplySink::SendFrame()`（`runtime/dispatch/TcpReplySink.cpp:234-260` 已有一次 `GameResponse` 解析，通过回调注册到 `GameTcpGatewayInternal` 避免反向依赖，与现有 `NoteControlBudget` 注册模式完全一致）：
     - `gr.has_enter_map() && gr.enter_map().ok()`：取 `enter_map().self().position()`（若无则取 `spawn_position()`）、`map_instance_id()`、`self().state_seq()`、`route_version()`；若 `map_instance_id` 变化，先清理旧坐标和 `viewer_state_seq` 再写入，并**重算当前 `slot->ledger` 内已有待发实体的 `layer`**。
     - `gr.has_move()` 且 `move().has_position()`（无论 `ok` 或拒绝回写权威点）：校验 `bind.generation` 未变、`map_instance_id` 匹配且 `move().state_seq() >= viewer_state_seq` 后更新 `viewer_x/viewer_z/viewer_state_seq`（拒绝时也带权威坐标，防止漂移；旧异步回包因 `state_seq < viewer_state_seq` 或 `generation` 不匹配被丢弃）。
     - `gr.has_full_snapshot() && gr.full_snapshot().ok() && gr.full_snapshot().has_self()`：更新 `map_instance_id`、`self.position`、`self.state_seq`。
     - `gr.has_respawn() && gr.respawn().ok() && gr.respawn().has_self()`：更新 `self.position`、`self.state_seq`。
     - `gr.has_leave_map() && gr.leave_map().ok()`：清除 `viewer_known = false` 及坐标。
   - **切线/传送门/重连隔离**：
     - `BeginBoundMapOrchestration`（`GameTcpGatewayOnMessage.cpp:174`）在 `ApplyRoute` 切换 `map_instance_id` 时若地图变更，清除旧地图 `viewer_known`。
     - `RememberBind()`（`GameTcpGatewaySend.cpp:274`）若同一 `conn_id` 被复用或重连绑定新 `generation`，强制 `EraseMoveSlot(conn_id)` 或重置 `viewer_known/viewer_generation`。
     - `ForgetBind()` / `MarkAuthoritativeLogout()` 已有 `EraseMoveSlot(conn_id)`，保持不变。
3. **重分类机制**：当观察者自身坐标更新移动超过阈值（如 `>= 1.0m`）或新进图时，在 `slot->mu` 内遍历 `slot->by_entity` 更新 `ledger` 中每个待发实体的 `layer`（`entities_` 上限 200，耗时 <5us）。
4. **低开销分层决策统计**：新增原子计数器 `lunaserver_aoi_layer_classify_total{result="near|far|unknown_viewer|self"}`，O(1) 无锁，便于第一时间验证分层是否生效。
5. **锁顺序与线程安全**：坐标更新在连接所属 `EventLoop` 的 `TcpReplySink` lambda 内获取 `g_bind_mu`（读锁查当前 `generation/map_instance_id`）→ 释放 → 获取 `g_move_slots_mu`（读锁取 `slot`）→ 释放 → 获取 `slot->mu`，与 `OfferCoalescedMove` 锁顺序严格一致，杜绝死锁。
6. **兼容路径**：坐标缺失（`!viewer_known`）时保持回退 `layer = 1`（近层），与原安全兜底一致。

#### 7. 预期收益、风险、兼容性、测试与回滚
- **预期收益**：使 `AoiV2Layers` 与 75%/25% 近远配额真正生效；`>32m` 实体不再与 `<32m` 近战实体平等争抢名额，慢客户端降级时的 `far_interval_scale_=2` 真正只降远层不伤近层。
- **潜在风险**：若某个切图路径（如跨服/传送门）响应未携带新 `map_instance_id`，可能短暂使用旧坐标 → 通过 `ApplyRoute` 变更时主动清零 + `map_instance_id` 校验防护。
- **行为兼容性**：不改任何协议字段，客户端无感知；`LUNASERVER_AOI_V2_LAYERS=0` 时行为完全不变。
- **测试方案**：新增确定性单测 `test/aoi_viewer_layer_test.cpp` 覆盖全部 10 项要求（首次进图初始化、近距/远距分类、32m 边界 `d==32` 为近/`d>32` 为远、观察者移动后重分类、同实体跨边界、重连隔离、切线清除、旧异步回包 `state_seq`/`generation` 拦截、未知坐标兼容路径）。
- **回滚方案**：单独立 commit，直接 `git revert` 即可恢复原行为。

---

### P0-02：MOVE 预算窗口与重新调度机制

#### 1. 源码路径、符号与行号（【源码确认】）
- `runtime/aoi/AoiEgressBudget.cpp:9-32`：`EgressBudgetBytesPerSec()`
- `runtime/aoi/AoiEgressBudget.cpp:34-111`：`DecideMoveBudgetLimit()`（第 37-42 行 1000ms 固定窗口重置；第 96-107 行 `limit <= 0` 直接休眠到窗口末尾 `*wait_ms = 1000 - (now - budget_window_ms_)`）
- `runtime/aoi/AoiMoveCoalesceLedger.h:91-104`：`NoteControlWire()`（同样按 1000ms 固定窗口清零 `budget_bytes_` 与 `control_bytes_`！）
- `runtime/aoi/AoiMoveCoalesceLedger.h:153-269`：`Pick()`（第 163 行 200ms 最小帧间隔检查；第 238-245 行 `near_move::picked`/`slot_wait` 统计）
- `runtime/aoi/AoiMovePolicy.cpp:7-42`：`RemainingMoveBytes()`、`MoveEventLimit()`
- `game/gateway/tcp/GameTcpGatewayMoveFlush.cpp:67-121`：`ApplyMoveCommit()`（写出成功后 `ScheduleFlushMove(..., 0.0)` 立即续排）
- `game/gateway/tcp/GameTcpGatewayMoveFlush.cpp:149-163`：`PickMovesLocked()`（按 `BoundPlayerCount()` 均分每连接预算）
- `game/gateway/tcp/GameTcpGatewayMoveFlush.cpp:401-491`：`FlushMoveSlot()`（调用 `PickMovesLocked`、`FitMoveFrame`、`NoteParked`、`SendPickedMoves`）
- `game/gateway/tcp/GameTcpGatewayInternal.cpp:293-307`：`NoteControlBudget()`；`347-411`：`OfferCoalescedMove()`

#### 2. 完整调度链路与预算账本核算（【源码确认】+【运行时实测】）
```
OfferCoalescedMove → slot->ledger.Offer()
  → if (!slot->scheduled) { slot->scheduled = true; QueueFlushMove(); }
  → FlushMoveSlot (EventLoop)
    → PickMovesLocked: per = EgressBudgetBytesPerSec() / BoundPlayerCount()
        [实测: 2600kbit * 0.85 / 8 / 2 = 138,125 B/s per GW; 100 conns → per = 1,381 B/s]
        [retrans_reserve 5% → ceiling = 1,311 B/s; move_floor 20% → floor = 276 B/s]
    → DecideMoveBudgetLimit:
        if (now - budget_window_ms_ >= 1000) { budget_bytes_=0; control_bytes_=0; }  ← 1000ms 固定窗口!
        remain = max(ceiling - control_bytes_ - budget_bytes_, floor - budget_bytes_)
        limit = (remain - 66) / 58
        if (limit <= 0) { *wait_ms = max(50, 1000 - (now - budget_window_ms_)); return 0; }
    → wait_ms > 0 时: ScheduleFlushMove(delay = wait_ms / 1000.0) [保持 slot->scheduled = true!]
    → picked 非空时: FitMoveFrame → NoteParked → TrySendLatestMove → ApplyMoveCommit → NoteKernelWrite
        → budget_bytes_ += frame_bytes + 66; last_written_flush_ms_ = now;
        → if (!by_entity.empty()) ScheduleFlushMove(..., 0.0)
```

#### 3. 逐项排查结果与已确认根因（【源码确认】+【运行时实测】）
1. **根因 1：1000ms 固定翻滚窗口造成周期性饥饿（直接解释 `near_p99 ≈ 830ms` 与 `slot_wait=0 / budget_wait=0~2`）**（【源码确认】+【运行时实测】）：
   - 窗口启动 `t = 0` 时 `budget_bytes_ = 0, control_bytes_ = 0`，单次 `Pick()` 得到高额度并消耗掉整秒大部分 MOVE 额度（或第 1~2 次 flush 即用尽）。
   - `t ≈ 200ms` 时控制帧（`move_reply` + `reply`）累加把 `remain` 压到 0，`DecideMoveBudgetLimit` 返回 `limit = 0`，并直接令 `*wait_ms = 1000 - 200 = 800ms`！
   - 在 `t = 200ms` 时刻，槽内新到的实体入槽不足 500ms（`age < kNearWatchMs`），因此 **`near_move::budget_wait` 未被累加（实测 A/B=0, C=2）**；随后连接沉睡整整 ~800ms（`slot->scheduled == true`，新 MOVE 入槽也不会提前唤醒），直到 `t = 1000ms` 窗口重置时这些实体年龄已达 **500~950ms**！
   - `t = 1000ms` 醒来后窗口归零、`limit` 突增至 15~21，一次性把全部超 500ms 实体选走，故 **`near_move::picked = 60,464~66,546` 而 `near_move::slot_wait = 0`**！
2. **根因 2：窗口重置清零 `control_bytes_` 造成“控制帧后至”导致的 +36% 预算超支**（【源码确认】+【运行时实测】）：
   - A 组实测 `gw-0` 180 秒：控制帧线上字节 `21.00 MB`（`1,167 B/s/conn`）+ MOVE 线上字节 `11.05 MB`（`614 B/s/conn`）= **`1,781 B/s/conn`**，大幅超出 `ceiling = 1,311 B/s/conn`！
   - 原因正是 `t = 0` 窗口翻滚瞬间 `control_bytes_` 被归零，MOVE 在控制帧尚未到达前抢跑消费，随后控制帧又无条件通过 `NoteControlWire` 入账，令实际总流量（`2.81 Mbps` 估算）击穿 `2.60 Mbps` 物理上限！
   - 更糟的是，两处都在翻滚窗口（`NoteControlWire:94` 与 `DecideMoveBudgetLimit:37`），且 `NoteControlWire` 在没有 `FlushMoveSlot` 时也能重置 `budget_bytes_=0`，进一步放大了突发与超支！
3. **根因 3：小批高频写出浪费头字节 & 估算偏差**（【源码确认】+【运行时实测】）：
   - 实测 A 组 `gw-0` `41,810` 帧共携带 `106,324` 事件 → **平均仅 `2.54` 事件/帧**（中位数仅 `2` 事件/帧，载荷 `159 B`，加上 `66 B` TCP/IP 头，协议头占比 **29.3%**）。
   - `kAoiMoveExtrapEventBytes = 58`，但实测含 `player_name` + `hp/max_hp` + 外推字段后 `2` 事件帧载荷已达 `159 B`（约 `70 B/事件 + 18 B 包壳`），估算偏低约 17%，触发 `FitMoveFrame` 频繁截断。
4. **根因 4：慢客户端计时被预算推迟掩盖或误触发**（【源码确认】+【运行时实测】）：
   - 实测 A/B/C 组单网关出现 **`aoi_slow_degrade = 37~65`、`aoi_slow_clear = 17~31`**！虽然 `FlushMoveSlot:466` 在 `wait_ms > 0` 时调用 `slow.NoteServerDeferred(now)`，但当连接长时间只有 `control` 写出或 `slot->by_entity` 为空后又入槽、`Pick` 在 `interval` 内或 `ClearSlot` 清槽后再恢复时，需专项观测每次 `slow_degrade`/`slow_clear` 的真实触发原因（**【待验证假设】**）。
5. **排查未见异常项**（【源码确认】+【运行时实测】）：
   - 控制消息与 MOVE 预算**无重复计费**（`AoiNoteTxBytes:372` 明确 `if (frame != Move)` 才调 `NoteControlBudget`；MOVE 在 `NoteKernelWrite:319` 记入 `budget_bytes_`）。
   - `ControlResponseOutbox` 峰值均为 `0`（A/B/C 组均未阻塞 MOVE）。

#### 4. 修改方案（【优化建议】—— 涉及调度模型变化，须确认后实施）
1. **第一步（无行为变化，先上观测）**：在 `AoiMoveCoalesceLedger` 增加低开销观测指标：
   - 首次入槽到首次 `Pick` 耗时、首次 `Pick` 到 `NoteKernelWrite` 耗时；
   - 预算不足等待时长分布、计划唤醒 vs 实际唤醒漂移；
   - 分层（near/far）实际发送间隔分位数。
2. **第二步（平滑令牌桶 + 滑窗控制帧抵扣，需人工确认）**：
   - **替换 1000ms 固定翻滚窗口为连续平滑令牌桶（Token Bucket）**：
     - 速率 `rate = ceiling`（字节/秒，严格守恒，**绝不提高总预算**）；
     - 桶上限（突发容忍 `burst`）设为 `min(ceiling, max(one_frame_wire, ceiling * 250 / 1000))`（例如 250ms 突发上限 ≈ `328 B`~`450 B`，杜绝单次 `t=0` 吐出整秒 1311B 突发！）；
     - **控制帧扣减与 MOVE 保底（`floor`）分离但平滑**：
       - 控制帧通过 `NoteControlWire` 消耗**共享桶**（可扣至负值下限 `-ceiling * 0.5`，避免窗口重置清零导致 +36% 超支！）；
       - 同时为 MOVE 维护独立**保底令牌桶**（速率 `floor_rate = budget * floor_percent / 100`，突发上限 `floor_rate * 0.5`），`available_move = max(shared_tokens, floor_tokens)`。
     - **精准唤醒时间计算**：当 `available_move < min_wire_needed`（单事件最小线字节 `est_bytes + kOnWireHeaderBytes`）时，精确计算补充到目标帧（如近层存在 `age >= 200ms` 则需 1 事件即可唤醒，否则凑齐 `2~4` 事件）所需毫秒数 `wait_ms = ceil((need - available) * 1000 / effective_rate)`，钳位在 `[50ms, 500ms]`，消除 800ms 空档！
   - **校准 `kAoiMoveExtrapEventBytes`**：按实测帧长校准为 `70`（单测同步校验），减少 `FitMoveFrame` 截断浪费。
3. **收益与诚实边界**：
   - 在当前 200 人 / 2.6 Mbps 条件下，由于 `MoveRsp` + `Combat` 控制帧已经占去约 `1.17 KB/s/conn`，单纯平滑令牌桶**无法凭空变出更多字节**，但能**把 800ms 周期性饥饿打平到 200~350ms 均匀节拍**，并消除窗口重置带来的 +36% 突发超发（直接降低 `htb 1:10` 队列抖动与丢包）。
   - 要把 `near_p99` 稳定压到 `<300ms` 且维持 `<= 2.3 Mbps`，**必须配合 P0-05 降低 `MoveRsp` 和小包头开销**，把省下的带宽自然还给共享令牌桶（无需调高任何出口预算阈值）。
- **测试方案**：使用注入式虚拟时钟单测验证（1）长周期预算守恒（不超 `ceiling`）、（2）瞬时突发受 `burst` 限制、（3）控制帧过载时 MOVE 仍守住 `floor` 且总超发受控、（4）多连接公平性与饥饿消除。
- **回滚方案**：独立 commit，可通过 `git revert` 完整回退至原 1000ms 窗口实现。

---

### P0-03：网络出口、丢包与 TCP 重传专项排查

#### 1. 分层流量核算（【运行时实测】）
基于 A/B/C 三组 180 秒原始采样（`output/a31add5-ABC-200-baseline.csv`、`/tmp/luna-*-a31-*/8080.*`、`8082.*`、`class.*`、`rtt.*`）：

| 层次 / 组成 | A 组（180s） | C 组（180s） | 折合带宽 / 占比 | 证据 |
|---|---:|---:|---|---|
| 应用层总帧字节（gw-0 + gw-1） | 38.78 MB | 37.11 MB | **1.65–1.72 Mbps** | `a31add5-ABC-200-baseline.csv` |
| — 其中 MOVE 推送帧（载荷+4B头） | 16.45 MB | 15.59 MB | 0.69–0.73 Mbps（42%） | 同上 |
| — 其中 MOVE 回包（载荷+4B头） | 14.50 MB | 14.11 MB | 0.63–0.64 Mbps（38%） | 同上 |
| — 其中 战斗推送+技能回包+ENTER/LEAVE | 7.83 MB | 7.41 MB | 0.33–0.35 Mbps（20%） | 同上 |
| Gateway 估算线字节（含每帧 66B 头） | **63.28 MB** | ~61 MB | **2.71–2.81 Mbps** | `8080/8082` `egress_wire_bytes_estimate` |
| `htb 1:10` 实际发送字节 | **58.62 MB** | **57.49 MB** | **2.555–2.605 Mbps**（顶格） | `class.18 - class.0` |
| `htb 1:10` 实际发送包数 | **358,974 pkt** | ~358k pkt | **~1,994 pkt/s**，均包长 **163.3 B** | `class.18 - class.0` |
| 纯协议头估算（`358,974 × 66B`） | **23.69 MB** | ~23.6 MB | **~1.05 Mbps（占线流量 40.4%）** | L2(14)+IP(20)+TCP(32) |
| `htb 1:10` 持续积压（standing backlog） | **20.4 KB / 145 pkt** | 持续积压 | **~63 ms 本地队列排队延迟** | `class.0` / `class.18` |
| `fq_codel 10:` 队列丢包 | **3,449**（0.952%） | **6,203**（1.699%） | 本机 AQM 主动丢包 | `baseline.csv` |
| 游戏端口 TCP 重传段 | **3,410**（0.289%） | **8,261**（0.713%） | A/B 组与本机丢包几乎 1:1 | `baseline.csv` |

#### 2. TCP 连接级画像（【运行时实测】via `rtt.10` / `rtt.18`）
201 条游戏连接全部处于高拥塞小窗口态：
- **A 组 `rtt.18`**：`rtt P50 = 110.4ms, P95 = 139.6ms, P99 = 164.3ms`；`cwnd` 全员被打到 **`min=2, P50=3, P95=3, max=3`**（`ssthresh=2`）；`rto P50 = 397ms`；`avg_payload_per_seg = 108.0 B`；**201/201 连接全部发生重传**（总重传 `5,040`，单连接最大 `158`）。
- **C 组 `rtt.18`**：`rtt P50 = 83.7ms, P99 = 142.1ms`；`cwnd min=1, P50=3, max=3`；`avg_payload_per_seg = 104.4 B`；**201/201 连接全部重传**（总重传 `11,045`，单连接最大 `92`）。

#### 3. 根因拆解：本机 qdisc 丢包 vs 公网链路丢包（【运行时实测】+【源码确认】）
1. **A/B 组几乎 100% 重传源于本机 `htb 1:10 + fq_codel`**：
   - A 组游戏队列丢包 `3,449` vs 游戏端口 TCP 重传 `3,410`（差仅 39）；B 组 `4,552` vs `4,510`（差仅 42）！
   - 根因链条：`TCP_NODELAY=1`（`TcpConnection.cpp:99`）逐条小帧直写（`MoveRsp` 76B、`cast` 71B、`damage` 52B、`buff` 47B、`MOVE` 均 2.54 事件 159B）→ 平均线包长仅 `163.3 B`（40.4% 纯协议头）+ P0-02 窗口翻滚超发 → 线上总需求 **`~2.81 Mbps > 2.60 Mbps` `htb` ceil** → `htb 1:10` 形成持续 `~20KB / 145 pkt`（`~63ms`）队列积压 → 触发 `fq_codel target=5.0ms` 持续 AQM 丢包 → 201 条连接 `cwnd` 全部坍缩至 `2~3`。
2. **C 组存在额外的公网抖动/重传放大**（【运行时实测】+【待验证假设】）：
   - C 组队列丢包 `6,203` 但游戏端口 TCP 重传达 `8,261`（多出 `~2,058` 段，占 25%）；同时 `10s` 窗口内游戏出口均速反而略降到 `2.555 Mbps`，说明 C 组测试窗口内还叠加了部分公网链路丢包或 SACK/TLP 额外重传，不能简单归因于 `LUNASERVER_AOI_NEAR_PRIORITY=1`。
3. **当前已有的未开启降头机制**（【源码确认】）：
   - `TcpConnection::TrySendSmallPush()`（`TcpConnection.cpp:397-426`）已实现 1ms `TCP_CORK` 合并同连接普通战斗推送（`LUNASERVER_PUSH_BATCH_SMALL=0`，当前关闭），开启后可将单次技能同时下发的 `cast + damage + buff`（3 个 50~70B 小包）合并成 1 个 TCP 段，每轮省下 `132 B` TCP/IP 头。

#### 4. 优化方案（【优化建议】—— 严禁修改 tc / 带宽 / 内核参数）
全部在应用层治本：
1. 修复 **P0-02 预算窗口超发**（把 `control_bytes_` 跨窗真实扣减，不再让总需求击穿 `2.60 Mbps`）；
2. 实施 **P0-05 降低移动与战斗小包数量与头开销**（每连接发包率下降 → 平均包长从 `163 B` 提升至 `300+ B` → 纯协议头从 `1.05 Mbps` 降至 `~0.4–0.5 Mbps`）；
3. 评估开启已有开关 `LUNASERVER_PUSH_BATCH_SMALL=1`（须经确认并单测+压测验证，且仅合包不改可靠性）。

---

### P0-04：单连接写队列满及战斗消息丢失治理

#### 1. 源码路径、符号与行号（【源码确认】）
- `game/logic/GameLogicCombat.cpp:502, 526, 553`：`cast` / 非击杀 `damage` / `buff` 以 `reliable=false, coalescable=false` 发送
- `game/logic/rpc/GameLogicPush.cpp:88-227`：`PushGrouped()` 调用 `GatewayPushClient::PushBatch()`
- `game/gateway/push/GatewayPushServer.cpp:173-201`：`PushBatch()` 不可靠非 AOI 消息走 `SendBySession(..., false)`，失败后计 `send_pressure::Reject(reliable=0, aoi=0)`
- `runtime/outbox/PushAdmit.cpp:58-75`：`env.send(frame) == 0` 且 `!msg.reliable` → 返回 `PushAdmitReason::SendFailed`
- `game/gateway/tcp/GameTcpGatewaySend.cpp:170-178, 137-167, 46-110`：`SendCoalescedOrNow` → `TrySendFrame(urgent=false, batchable=true)` → `WriteFrameOnConn` → `TrySendSmallPush` → `TrySend` → 失败时调 `AoiNoteFrameWrite(..., QueueFull)`
- `runtime/aoi/AoiEvidenceFrame.cpp:48-55`：非 `aoi_delta` 的战斗推送被归入 `AoiWriteFrame::Reply`，产生 `write_fail_total{frame="reply",reason="queue_full"}` 及 `reply_traffic::Note(kind, size, false)`
- `tcp/TcpConnection.cpp:105, 45, 813, 899-909`：**核心水位冲突处**！

#### 2. 完整调用链与已确认根因（【源码确认】+【运行时实测】）
```
GameLogicCombat::EmitCombatOutput (cast/damage/buff, reliable=0, coalescable=0)
  → GameLogicPush::PushGrouped → GatewayPushServiceImpl::PushBatch
  → AdmitPushItem → GatewayConnRegistry::SendBySession(urgent=false)
  → SendCoalescedOrNow → OfferCoalescedMove (非纯MOVE, 返回false, batchable=true)
  → TrySendFrame(urgent=false, batchable=true) → WriteFrameOnConn
  → live->TrySendSmallPush(frame) [因 LUNASERVER_PUSH_BATCH_SMALL=0 回退到 TrySend(frame)]
  → SendInternal(soft_drop=true, urgent=false, control=false, ignore_unsent_cap=false)
    TcpConnection.cpp:904-907:
      pending = UnsentBytes() + send_buf_->readablebytes();
      cap = urgent ? 32768 : 8192;              ← 仅 8 KB!!
      if (pending > 0 && pending + len > 8192)
          return send_pressure::Refuse(NormalCap);  ← A组 gw-0 实测 exact=18!!
  → WriteFrameOnConn 返回 0，记 write_fail_total{frame="reply",reason="queue_full"} += 18
  → AdmitPushItem 返回 PushAdmitReason::SendFailed
  → GatewayPushServer 记 gateway_push_rejected_total{reliable="0",aoi="0"} += 18
```

- **【运行时实测】100% 精确吻合**：
  - A 组 `gw-0 (8080.18)` 实测：
    - `lunaserver_socket_refused_total{reason="normal_cap"} = 18`（其余 `parked_bulk / urgent_cap / move_cap / control_cap / buffer_limit / write_error` **全部为 `0`**！）
    - `lunaserver_write_fail_conn_top{rank="1",conn="96"} = 18`
    - `lunaserver_write_fail_total{frame="reply",reason="queue_full"} = 18`
    - `lunaserver_gateway_push_rejected_total{reliable="0",aoi="0"} = 18`
    - `lunaserver_control_outbox_peak_bytes = 0`（应用队列根本没满，真正超标的是 **内核 `SIOCOUTQNSD` (`UnsentBytes()`) + `send_buf_` > 8KB**！）
- **【源码确认】结构性水位倒挂（MOVE 挤占战斗推送的铁证）**：
  - `TcpConnection.cpp:45, 105, 813` 允许 `TrySendLatestMove` 在 `UnsentBytes() <= 16 KB`（`kLatestMoveKernelBudget = 16384`）时继续往内核写 MOVE 帧；
  - 而 `SendInternal` 对不可靠战斗推送（`Cast` / `Damage` / `Buff`）施加的 `NormalCap` 却只有 **`8 KB`**（`TcpConnection.cpp:905`）！
  - 因此当某条连接（如 `conn 96`）因网络重传或 MOVE+回包突发导致内核未发送队列处于 **`8 KB ~ 16 KB`** 区间时：**MOVE 和回包可以继续写进内核，反而把优先级更高的战斗事件（`Cast/Damage/Buff`）直接拒绝丢弃**！
  - 此外，`WriteFrameOnConn` 在普通推送失败时**不会调用 `DropQueuedAoiMoveFrames()`**，且 `AoiEvidenceFrame.cpp:54` 把战斗推送写失败归入 `frame="reply", reason="queue_full"`，掩盖了“内核 `normal_cap` 触发”的真实原因（无重复计数，三组指标分别在 socket 层、frame 层、PushBatch 层统计）。

#### 3. 修改方案（【优化建议】—— 涉及准入策略，须确认后实施）
不简单粗暴放大全局缓冲，不把所有战斗消息改为可靠消息，不引入无限重试：
1. **消除水位倒挂（优先级治理）**：
   - 将 MOVE 停止继续往内核灌字节的软水位（或在 `TrySendLatestMove` 前的准入检查）与不可靠战斗推送分层，例如：给普通战斗推送保留 `8KB ~ 16KB` 的优先余量（`MOVE` 在 `UnsentBytes() > 8KB` 时提前停放让出空间，而不可靠战斗推送允许使用到与 `TCP_NOTSENT_LOWAT` 一致的 `16KB` 内核窗口，且当 `send_buf_` 里存在未进内核的旧 MOVE 帧时，战斗推送可先 `DropQueuedAoiMoveFrames` 腾出空间再试一次）。
2. **连接级背压与慢连接隔离**：
   - 当某连接 `UnsentBytes() > 8KB` 时，立即暂停该连接新 MOVE 写入内核（只留在槽里合并最新坐标），优先保障 `Control` + `Reliable` + `Combat` 通过。
3. **可观测性补强（无行为变化）**：
   - 在 `AoiEvidence` 区分 `queue_full` 子原因（应用队列满 vs 内核 `normal_cap`）及按 `conn_id` 记录最近失败原因分布，避免把 `normal_cap` 混记为 `frame="reply", reason="queue_full"`。
4. **关键状态收敛**：
   - 击杀伤害（`target_killed=true`）、战利品（`combat.loot.v1`）、预警（`combat.telegraph.v1`）、复活全量快照（`world.snapshot.v1`）保持现有 `reliable=true` 不变；非击杀伤害/Buff 丢失后，下一次伤害或定期快照可自然收敛血量。

---

### P0-05：降低移动消息出口成本

#### 1. 源码路径、符号与行号（【源码确认】）
- `proto/game.proto:867-889`（`EntitySnapshot`）、`949-957`（`MoveRsp`）、`959-969`（`AoiEvent` / `AoiDelta`）、`1212-1220`（`GameResponse`）
- `game/logic/GameLogicMap.cpp:314-325`：`HandleMove()` 填充 `MoveRsp` 并调 `CompactMoveReply(*rsp)`
- `game/logic/MoveReplyText.h:8-12`：`CompactMoveReply()`（当 `LUNASERVER_MOVE_COMPACT_REPLY=1` 时仅清空顶层 `rsp.message("ok")`，省 4 字节）
- `game/logic/EntitySnapshotWriter.cpp:9-31`：`FillMoveSnapshot()` 直接调用 `FillEntitySnapshot()`，**每条 MOVE 推送都重复携带 `player_name`、`hp`、`max_hp`、`y`**！
- `game/gateway/tcp/GameTcpGatewayMoveFlush.cpp:419-420`：每帧 `AoiDelta` 设置 `notify.set_message("aoi")`（+5B）
- `game/gateway/tcp/GameTcpGatewayMoveFlush.cpp:151-162` & `AoiMoveCoalesceLedger.h:36-43`：MOVE 合帧打包
- `test/aoi_move_frame_size_test.cpp`：实测纯 MOVE 帧长基准（无 `player_name/hp` 时 1 事件 54B、40 事件 1498B = 38B/事件）

#### 2. 精确字节与带宽分解（【源码确认】+【运行时实测】）
基于 A 组 180 秒双网关实测数据：
1. **`MoveRsp`（占应用层出口 38%，占总线上出口 46.3%！）**：
   - 请求量：`191,039` 次 / 180s = `1,061 req/s`（每机器人 `~5.3 Hz`，远高于预期 SparsePatrol 频率！原因见下第 3 点与 P1-06！）。
   - 单条 `MoveRsp` 应用层帧长 **`~76 B`**（4B 长度头 + `GameResponse` 顶层 `seq` + `ok` + `message("ok")`(4B) + `server_time_ms`(10B) + `trace_id`? + `MoveRsp` 内层 `ok`(2B) + `position`(17B) + `yaw`(5B) + `state_seq`(3-4B) + `server_time_ms`(10B) — 注意顶层和内层**重复携带两个 `server_time_ms`**，约 10B 冗余！）。
   - 加上每条独立 TCP 段 `66 B` 头 = **`142 B/条` × `1,061/s` = `1.205 Mbps`**！
   - 仅靠 `LUNASERVER_MOVE_COMPACT_REPLY=1` 每条只省 `4 B`（`76 → 72 B`，含 66B 线头后 `142 → 138 B`，总带宽仅省 `~0.034 Mbps` = **1.3%**，收益极微）。
2. **AOI MOVE 推送（占应用层出口 42%，占总线上出口 34.6%！）**：
   - `82,464` 帧 / 180s = `458 帧/s`，`211,126` 事件，**平均 `2.56` 事件/帧**，载荷中位数 `159 B`（约 `70 B/事件`）。
   - **字段冗余**：`EntitySnapshotWriter.cpp:28-31` 中 `FillMoveSnapshot` 直接复用 `FillEntitySnapshot`，导致每次移动推送都重复编码 `player_name`（`"Bot095"` = 8B）、`hp/max_hp`（6~8B）、`move_start_ms`（10B）与 `AoiEvent.server_time_ms`（10B）。注：注释 `AoiMoveCoalesceLedger.h:33` 提醒，若客户端会用 `EntitySnapshot` 里的 `hp/max_hp` 覆盖显示，**严禁在未同步修改客户端前直接去掉 `hp/max_hp`/`player_name`**！
   - **包头浪费**：因为平均仅 `2.56` 事件/帧，`82,464 × 66 B = 5.44 MB`（`0.24 Mbps`）花在 TCP/IP 头。
3. **【运行时实测】发现的巨额隐性浪费——压测机器人的“追怪高频移动”！**
   - 正常 `BotMovementSettings.SparsePatrol = true` 应该每 10~30 秒才发 1 个 MOVE（200 机器人仅 `~10–20 req/s`）。
   - **为什么实测 `MoveReq` 高达 `1,061 req/s`（`5.3 Hz/人`）？！**
   - 看 `FirstFPS/Assets/Luna/Runtime/LoadTest/LoadTestBot.cs:1357-1369`（【源码确认】）：
     - 在 `SparseMoveLoopAsync` 里，只要 `TryCombatStep` 返回 `true`（找到怪物在 110m 内并处于追击状态），就绕过 Sparse 巡逻，每 **`350ms` 发一条短步 MOVE**（`2.86 Hz`）！
     - 而对于走 `DenseMoveLoopAsync` 或不断追怪/重发移动的机器人，更会跑到 **`5 Hz`**！实测 `191,039 / 180 / 200 = 5.31 req/s/bot`（需核实压测时 `SparsePatrol` 配置是否为关，或 `Dense` 循环在跑 —— **【待验证假设】**，因为仅靠 `350ms` 节流上限是 `2.86 Hz`，能达到 `5.31 Hz` 说明压测跑的是 `DenseMoveLoopAsync` 或 `TargetHz=5`！）。
   - **定量冲击**：每条 `MoveReq` 必然触发 1 条 `MoveRsp`（`142 B` 线字节），`5.3 Hz × 200 人 = 1.205 Mbps` 直接吃掉近一半带宽！

#### 3. 优化方案分级（【优化建议】）
- **A. 服务端单侧兼容优化（不改协议字段编号、不破坏客户端兼容）**：
  1. 配合 P0-02 平滑令牌桶 + 适度凑批（如近层允许短窗 50~80ms 合并），把 MOVE 均事件数从 `2.5` 提到 `5~8` 事件/帧，直接削减 MOVE TCP/IP 头开销约 `0.10–0.14 Mbps`；
  2. 在 `GameLogicMap.cpp:314-325` 确认客户端不读取外层 `rsp.server_time_ms` 与内层 `move.server_time_ms` 重复字段前**暂不删除任何字段**；若开启 `LUNASERVER_MOVE_COMPACT_REPLY=1` 仅省 4B/帧（约 `0.03 Mbps`），收益有限不作为主手段；
  3. 对同连接普通战斗推送（`cast/damage/buff`，454 帧/秒）开启 `TrySendSmallPush` 1ms `TCP_CORK` 合包（`LUNASERVER_PUSH_BATCH_SMALL=1`，需确认），预计可省 `~0.15–0.20 Mbps` TCP/IP 头。
- **B. 需服务端 + Unity 客户端协同的协议优化（本轮仅出方案、须单独确认后再做）**：
  1. **MOVE 推送精简**：客户端 `AoiDelta` `op=2` 仅在字段非空/非零时更新 `player_name/hp/max_hp`（已在 `ENTER` 与 `Damage` 同步），服务端 `FillMoveSnapshot` 省略静态 `player_name` 与未变化 `hp/max_hp` → 每事件由 `~70 B` 降至 `~48 B`（省 **~31%** MOVE 载荷，约 `0.22 Mbps`）。
  2. **同连接帧级短窗合写（3~5ms micro-coalescing）**：将同连接上短时间内的 `MoveRsp` + `Combat Push` + `AOI MOVE` 拼入同一 `write()` 系统调用，把平均包长从 `163 B` 拉升至 `350–500 B` → **仅此一项即可回收 `0.4–0.6 Mbps` 纯 TCP/IP 协议头**，无需丢任何业务消息！

---

## 三、P1 问题逐项根因分析与方案

---

### P1-01 & P1-02：`PlayerSerialQueue` 尾延迟与战斗输出 RPC 阻塞（高度耦合，联合分析）

#### 1. 源码路径、符号与行号（【源码确认】）
- `game/logic/rpc/GameLogicBrpcServer.cpp:156-162`：`PlayerSerialQueue::Instance().Start(0)`（4 vCPU 上 `hc / 2 = 2` 个分片！）；`PlayerSerialQueue::MapMailbox().Start(map_shards)`（`map_shards = 4`，按 `map_instance_id % 4` 哈希）
- `runtime/dispatch/PlayerSerialQueue.cpp:26-30, 103-108`：`ShardIndex = player_id % n`；`Start(0)` 默认 `hc / 2 = 2` 线程
- `game/logic/rpc/GameLogicDispatch.cpp:208-256`：`ExecuteDispatch()` 在 `PlayerSerialQueue` 工作线程中把任务投递到 `MapMailbox`，然后 **同步阻塞在 `ev->wait()`** 直到 `MapMailbox` 执行完毕！
- `game/logic/GameLogicCombat.cpp:206-365`：`HandleReleaseSkill()` 在 `MapMailbox` 单线程内直接调用 `EmitCombatOutput(combat_out)`（第 344 行）
- `game/logic/GameLogicCombat.cpp:450-587`：`EmitCombatOutput()` 中因 `LUNASERVER_COMBAT_BATCH_PUSH=0`，每个 `cast`、每个 `damage`、每个 `buff` 分别调用 `SendCombatItems` → `GameLogicPush::PushGrouped`
- `game/logic/rpc/GameLogicPush.cpp:117-141`：`PushGrouped()` 对 `by_gw` 中每个 Gateway（`gw-0` 与 `gw-1`）**串行同步调用 `GatewayPushClient::PushBatch()`**！

#### 2. 完整阻塞链路与实测数据（【源码确认】+【运行时实测】）
```
bRPC Dispatch (Move / ReleaseSkill)
  → PlayerSerialQueue::Instance() [仅 2 个分片线程，每线程扛 100 名玩家!]
    → ExecuteDispatch()
      → PlayerSerialQueue::MapMailbox().TryPost(map_id) [1002:1 全部 200 人落入同一条单线程!]
        → [PlayerSerialQueue 线程阻塞在 bthread::CountdownEvent ev->wait()!]
        → MapMailbox 线程执行 HandleReleaseSkill():
            1. CombatWorld::CastPlayerSkill 权威结算: 仅 0.028 ms!
            2. EmitCombatOutput() [仍在 MapMailbox 线程!]:
               - cast   → PushGrouped → 同步 bRPC gw-0 + gw-1 (2 次 RPC)
               - damage → PushGrouped → 同步 bRPC gw-0 + gw-1 (2 次 RPC)
               - buff   → PushGrouped → 同步 bRPC gw-0 + gw-1 (2 次 RPC)
               [合计单次施法 3~6 次同步 bRPC，均耗时 3.88~4.12 ms，>20ms 达 111~125 次!]
      ← MapMailbox 完成，唤醒 PlayerSerialQueue 线程
```
- **【运行时实测】数据完全印证**（C 组 `8090`，180s）：
  - `combat_stage_resolve`：`124,368 us / 4,490 = 0.028 ms`；
  - `combat_stage_skill_output`：`18,513,851 us / 4,490 = 4.12 ms`（`>20ms` 达 **111 次**）；
  - `grouped_push{path="combat",stage="rpc"}`：`14,059,766,424 ns`（**14.06 秒**，占 `grouped_push` 总耗时 **97.0%**），共 **`26,268` 次同步 RPC**（平均每次施法 5.85 次 RPC！）；
  - `dispatch_overlap{prior="release_skill",kind="move"}`：`399` 次重叠，均等待 **`11.14 ms`**；`{prior="release_skill",kind="release_skill"}`：`43` 次，均等待 **`12.20 ms`**；
  - `PlayerSerialQueue` 仅 2 分片，一旦 `MapMailbox` 被 1~2 次施法的同步 RPC 卡住 10~20ms，**全部 2 个 `PlayerSerialQueue` 线程同时被 `ev->wait()` 钉死**，导致后续所有玩家的 `Move` 在 `PlayerSerialQueue` 里排队超过 `20ms`（A/B/C 分别为 `1.245% / 1.352% / 3.293%`）！
  - 注：`map_queue > 20ms` 之所以只有 `0.05%`，是因为 **同一时刻最多只有 2 个 `PlayerSerialQueue` 线程能往 `MapMailbox` 投递任务**，拥堵全部被挡在了 `PlayerSerialQueue` 入口！这是“两级队列队头阻塞”的经典倒灌现象！

#### 3. 修改方案（【优化建议】—— P1-02 为高风险改动，须确认后分步实施）
- **低风险先手 1（P1-02A）**：启用已实现的 `LUNASERVER_COMBAT_BATCH_PUSH=1`（`CombatPushBatch.h` 已有完整可靠边界保护：遇 `target_killed` 自动 `Flush()` 不跨可靠边界），可将单次施法的 `cast + damage + buff` 合并为 **1 次 `PushGrouped`**（RPC 次数立减 **~60%**，从 `26,268` 降至 `~9,000`）。
- **低风险先手 2（P1-01）**：在 `GameLogicBrpcServer.cpp:156` 增加可配置分片数（4 核上从 `2` 调至 `4` 或 `8`，保持 `player_id % shards` 同玩家严格串行语义不变），并记录每分片深度与耗时分布，消除“2 个线程被 `ev->wait()` 全部钉死”的放大效应。
- **治本方案（P1-02B，须重点评审确认）**：**战斗权威结算与网络输出解耦**
  - **架构**：`MapMailbox` 仅执行权威结算（`0.028ms`）与写回 `profiles_`，构建不可变 `CombatOutputJob`（按 `map_instance_id` 保序投递至独立有界 `CombatPushQueue`，容量上限如 2048 批），立刻返回 `ReleaseSkillRsp`；
  - **失败/背压/顺序/停服语义**：
    1. **事件顺序**：同 `map_instance_id` 固定落入同一工作线程（单线程 FIFO 消费，保证同地图内 `cast → damage → kill → buff → telegraph` 严格有序）；与 AOI MOVE 的相对顺序同现有架构一致（AOI 本就走异步 `AoiLane`）；
    2. **可靠事件不丢失**：队列满时仅丢弃/合并 `reliable=false` 的纯表现帧，对含 `target_killed / loot / telegraph / monster ENTER-LEAVE` 的批次采用阻塞等待或同步直发兜底，**绝不丢弃可靠事件**；
    3. **战利品事务顺序**：`GrantCombatLoot`（含 GameDB 资产事务）保留在权威路径或独立可靠异步路径，不破坏资产原子性与 `EconomyLedger` 幂等；
    4. **停服排空**：在 `GameLogicBrpcServer::Stop()` 中按 `PlayerSerialQueue → MapMailbox → CombatPushQueue → AoiPublisher` 顺序排空（3000ms deadline），确保不丢尾部可靠事件。

---

### P1-03：AOI 发布队列与移动同步质量

#### 1. 源码路径、符号与行号（【源码确认】）
- `game/logic/GameLogicAoiPublisher.cpp:66-67`：`kAoiQueueCap = 64`, `kAoiLaneHoldMs = 150`
- `game/logic/GameLogicAoiPublisher.cpp:139-192`：`AoiLaneMain()` 等待 `AoiReadyToDrain(lane->q, early)` 或满 `150ms` 后整批出队，再同步 `PublishTaken` → `PushGrouped`
- `runtime/aoi/AoiPublishQueue.h:31-37`：`AoiReadyToDrain()`：`early && q.size() >= 48` 或队列中含非 MOVE（`ENTER/LEAVE`）立即唤醒
- `game/logic/GameLogicAoiPublisher.cpp:216-218`：`lane_i = batch.map_instance_id % g_aoi_lanes.size()`

#### 2. 现有数据与根因（【运行时实测】+【源码确认】）
- A/B/C 组（`8090`, 180s）：
  - MOVE 输入 `519k–563k`，入队合并 `20.6k–22.0k`（仅 `3.7%–4.0%` 命中率），出队 `3,250–3,897` 次（`~18–22 次/秒`），提前唤醒 `2,037–2,070` 次（`53%–63%` 触发 `q.size() >= 48` 提前唤醒），最老批平均年龄 **`44.36–50.84 ms`**，MOVE 淘汰 **`0`**。
  - `aoi_publish_worker_us_total = 18.57–21.45 s`（占单线程 180s 的 `10.3%–11.9%`），其中 `aoi_publish_push_us_total = 14.15–16.57 s`（**76% 花在同步 `PushGrouped` RPC 上**，均值 `4.3ms/批`）。
- **【源码确认】为什么最老批平均年龄约 `44–51ms`**：
  - 每次 `HandleMove` 投递 1 个 batch 进 `lane->q`，约 `1,061 Move/s` → 每秒约 `600–800` 批入队，凑满 `48` 批（`AoiReadyToDrain` 阈值）平均就需要 **`48 / ~1000 ≈ 45–50 ms`**！并非发布线程处理不过来（CPU 仅占 11%），而是 **48 批 / 150ms 的凑批等待阈值本身决定了 45–50ms 的平均批次年龄**！
- **【优化建议】**：
  - 在保持 `LUNASERVER_AOI_INGRESS_MERGE=1` 与 `LUNASERVER_AOI_EARLY_DRAIN=1` 且不盲目加线程的前提下，将 `kAoiLaneHoldMs`（当前 `150ms`）与提前唤醒批数阈值（当前 `48`）改为可观测可配置（例如实验评估 `hold = 40~50ms`、`early_batches = 24`，并把多 Gateway 的 `PushBatch` 改为并行发出降低 `4.3ms → ~2.2ms`），可把最老批平均年龄压至 `<30ms`；需注意缩短 hold 会轻微增加 `PushBatch` RPC 频次，须结合 Gateway CPU 权衡。

---

### P1-04：数据库与安全坐标持久化

#### 1. 源码路径、符号与行号（【源码确认】）
- `game/logic/GameLogicSafePosition.cpp:25-80`：`MaybePersistLastSafe()`（第 31-36 行 `flush_ms = 5000, flush_dist = 4.f, minimum = 2000`；第 43-52 行距离计算与 `Reserve()`）
- `game/logic/GameLogicSafePosition.cpp:82-137`：`FlushLastSafe()`（第 116 行固定传 `expected_version = 0`）
- `game/logic/SafePositionThrottle.h:6-29`：`SafePositionThrottle::Reserve()`
- `db/stores/LastSafePositionStore.cpp:173-257`：`LastSafePositionStore::Save()`（第 208-225 行无条件先 `SELECT position_version`；第 237-247 行再 `INSERT ... ON DUPLICATE KEY UPDATE`）

#### 2. 现有数据与已确认根因（【运行时实测】+【源码确认】）
- A/B/C 组（`8090` + `8094/8095`，180s）：
  - `safe_write_ok_total = 12,573–12,969`（**`70–72 次/秒`**），**100% 来自 `throttle` 普通移动保存**（`force` 极少），`UNKNOWN_RESULT = 0`，连接池等待 `db_pool_wait_ms` 全部 `<= 1ms`。
  - 宿主机磁盘忙碌率 **`42.15%–45.67%`**，IO 等待 **`6.58%–7.26%`**，磁盘写速率 **`4.2–4.3 MiB/s`**。
- **【源码确认】三处可无损优化点（不延长 2 秒最小保存周期、不放宽宕机回退 SLA）**：
  1. **每次保存多做一次无用 `SELECT`**：`LastSafePositionStore.cpp:208-225` 在 `expected_version == 0` 时（即 100% 普通节流保存路径！）仍先查一次 `SELECT position_version`，使 `70 次/秒` 变成 `140 条 SQL/秒`！实际当 `expected_version == 0` 时可直接单条原子 `INSERT INTO ... VALUES (..., 1) ON DUPLICATE KEY UPDATE ..., position_version = position_version + 1`（MySQL 一次语句完成，省去 50% SQL 往返；如需返回 `out_version`，仅在调用方需要时读取或保持兼容）。
  2. **坐标未变化仍触发写库 + 距离参照点错误**：`GameLogicSafePosition.cpp:43-51` 用本次 `e.x/y/z` 减去**上一次 `Move` 坐标（`slot.x/y/z`）**而非**上一次已落盘坐标（`persisted_x/y/z`）**，且即使 `dist == 0`（原地不动/重复包）也无条件置 `slot.dirty = true`，导致静止玩家每 5 秒仍写一次完全相同的坐标到 MySQL！记录 `persisted_x/y/z/map_template_id`，仅当坐标/地图真实变化（如位移 `>= 0.05m` 或 `map_template_id` 变化）才置 `dirty = true`，同时 `dist >= flush_dist` 按相对 `persisted` 坐标计算。
  3. **日志刷盘叠加贡献**（【运行时实测】）：需结合 P1-05，当前 `HandleReleaseSkill`（`GameLogicCombat.cpp:214, 361`）每次施法打 2 条 `LOG_INFO`（`25 次/秒 × 2`），且 `log/` 活跃文件持续增长至 91–127MB/进程，与 MySQL 共同贡献了 4.2 MiB/s 磁盘写。

---

### P1-05：磁盘容量与日志治理（严格只读盘点，未删除任何文件）

#### 1. 磁盘占用完整清单（【运行时实测】`df -h /` = `33G / 40G` = **88%**，`4.8G` 可用）

| 排序 | 目录 / 文件 | 占用空间 | 性质说明 | 是否可安全清理候选（待人工确认） |
|---:|---|---:|---|---|
| 1 | `/var/opt/rh` | **6.8 GB** | RedHat SCL 工具链（GCC 11 / devtoolset） | **不可删**（编译依赖） |
| 2 | `/root/project/projects/LunaFramework/build/test` | **5.1 GB** | Debug 未 strip 测试可执行文件（数十个静态链接二进制） | **高收益候选**（可清理旧产物或仅按需构建测试；需确认） |
| 3 | `/root/.cursor-server` | **3.1 GB** | 远程 IDE Server 多版本缓存 | **可排查历史版本**（需确认） |
| 4 | `/root/project/linuxp.zip` | **2.7 GB** | 历史压缩包备份 | **高收益候选**（需确认是否已转存） |
| 5 | `/tmp`（含 40+ 个 `luna-*` 临时压测/验证目录） | **2.0 GB** | 历史压测样本与验证临时文件（其中 3 个本次 A/B/C 样本各 21MB） | **中高收益候选**（保留近期样本，清理旧 `luna-verify-*` / 其他大文件；需先盘点 `/tmp` 大文件再确认） |
| 6 | `/root/.local` | **1.8 GB** | 用户级工具/依赖缓存 | 视用途待确认 |
| 7 | `/root/project/projects/LunaFramework/log` | **1.5 GB** | 活跃日志 `585 MB`（5 角色各 91~127MB）+ 历史归档 `1,008 MB`（Dec 10–16，未压缩） | **高收益候选**（历史归档 gzip 压缩率通常 85~92%，可省 ~900MB，或按保留天数清理） |
| 8 | `/usr/local` | **1.5 GB** | 本地安装的第三方库（bRPC / protobuf 等） | **不可删** |
| 9 | `/var/log/journal` | **1.1 GB** | systemd 日志 | **候选**（`journalctl --vacuum-size=200M` 可省 ~900MB；需确认） |
| 10 | `/root/project/projects/LunaFramework/build`（除 `test/` 外） | **0.6 GB** | `CMakeFiles` + `.a` 静态库 + 5 个正式服务二进制 | 正式进程运行中，**不可删** |
| 11 | `/var/lib/prometheus` | **370 MB** | Prometheus TSDB 数据 | 可配置 retention，暂不删 |
| 12 | `/var/lib/mysql` / `/var/lib/redis` | 极小（`12K` / `24K`） | （注：需复核 mysqld 实际数据目录是否在其他挂载或子目录） | **不可删** |
| 13 | 已删除但进程仍占用的文件（`lsof +L1`） | `< 20 KB` | 无空间泄漏 | 无问题 |

#### 2. 治理建议（【优化建议】—— 所有清理均须人工审批后执行）
1. **立即降水位至 `<75%`**（当前需释放 `>= 5.2 GB`）：仅清理/归档已确认的 `linuxp.zip (2.7G)` + 压缩/清理旧 `log/*.2026121* (~1.0G)` + `journal` 限额 `(~0.9G)` + `/tmp` 旧验证目录 `(~1.5G)` 即可释放 **`~6.1 GB`**，磁盘使用率降至 **`~72%`**（全程不动运行中的二进制、数据库和 `build/`）。
2. **长效机制**：
   - `log/LogFile.cpp` 支持按日/大小轮转后自动压缩或限制总容量（当前 `scripts/log_capacity.py` 已存在，可接入 cron 告警与轮转策略）；
   - 降低热路径 `LOG_INFO` 噪音（如 `GameLogicCombat.cpp:214,361` 每次施法双打 INFO 日志）。

---

### P1-06：机器人战斗覆盖率与客户端观测（`C:\Users\dongx\FirstFPS`）

#### 1. 源码路径、符号与行号（【源码确认】）
- `Assets/Luna/Runtime/LoadTest/LoadTestBot.cs:1357-1369`：`SparseMoveLoopAsync` 追怪分支（每 350ms 发移动）
- `Assets/Luna/Runtime/LoadTest/LoadTestBot.cs:2018-2109`：`TryCombatStep()`（第 2041-2044 行搜索半径默认 `110f`，`LUNA_LOADTEST_EXPAND_HUNT` 默认关闭）
- `Assets/Luna/Runtime/LoadTest/BotPushTracker.cs:253-261, 322-389`：`_monsters` 维护（`EnterMapRsp` 初始填充，收到 `op=3 LEAVE` 移除，收到 `CombatDamagePush` 标 `Alive=false`）
- `Assets/Luna/Runtime/LoadTest/BotMovementPlanner.cs:475-480`：`SparsePatrolController.KeepInside(entered, 96f)`（把每个机器人限制在自己出生点 96m 圆盘内巡逻）
- 服务端联动：`game/logic/GameLogicCombat.cpp:471, 579-581`：怪物 `ENTER(重生)/LEAVE(清尸)` 仅按 **`lifecycle_r = 80m`** 空间裁剪推送！

#### 2. 实测数据与已确认根因（【运行时实测】+【源码确认】）
解析 `FirstFPS/Logs/combat-bots-20261218-{121659,123130,130718}-*-logout.csv`（对应 A/B/C 三组 200 机器人）：
- 登出累计覆盖率：`173/200`（86.5%）、`184/200`（92.0%）、`181/200`（90.5%）；180s 采样窗口内约 `150–169/200`（75–85%）。
- **对全部 `cast == 0` 的 16~27 个机器人逐项归因（【运行时实测】）**：
  - `dead_steps = 0`、`in_range = 0`、`attempts = 0`、`rejected = 0`、`errors = 0`、`throttled_steps = 0`、`no_skill_steps = 0`！
  - **`99.3%–99.7%` 的步数全部卡在 `no_target`**（三组分别为 `101,573 / 102,271`、`76,903 / 77,170`、`85,649 / 86,151`），其余 `0.3%–0.7%` 为 `out_of_range`（追到一半目标被别人击杀）。
- **根因组合（【源码确认】）**：
  1. **出生离散 + 局部巡逻锁死**：机器人分布在出生盘外缘，`KeepInside(entered, 96f)` 使其仅在自身出生点周围随机走动，无法主动向刷怪区靠拢；
  2. **110m 搜索半径 & 未开启扩大搜怪**：`TryFindNearestAliveMonster(_pos, 110f)` 且 `LUNA_LOADTEST_EXPAND_HUNT` 关闭（`expanded_steps = 0`）；
  3. **80m 怪物重生推送断层**：怪物死亡并重生时，服务端仅向 `<= 80m` 玩家发 `op=1 ENTER`（`GameLogicCombat.cpp:579`）；距刷怪点 `80~110m` 的机器人初始快照里的怪物被打死后，**永远收不到该怪物的重生 ENTER**，导致客户端 `_monsters` 表内不再有该存活怪，长期陷入 `no_target`！

#### 3. 压测端修改与观测方案（【优化建议】—— 仅改 `LoadTest/`，严禁触碰正式客户端玩法，改前先完整备份）
1. **压测端观测补全**：在 `LoadTestBot.CombatCsv()` 新增每机器人：`first_cast_ms`（进图到首次成功施法耗时）、`known_alive_monsters`、`nearest_monster_dist`、`move_send_hz`、`move_ack_interval_p95_ms`、`authority_err_p95_m`，便于精准归因。
2. **压测机器人搜怪策略改进（仅压测端）**：
   - 连续 `no_target` 超过阈值（如 5 步）时，默认自动扩大已知存活怪搜索半径（无需手动配 env），若仍无存活怪，则向地图已知刷怪中心/最近活跃战斗区（或 `entered` 附近已观测到怪物死亡坐标）走一段搜寻路线，而不是在远离怪区的出生点死循环；
   - 核实并控制压测端移动发送频率（修复若处于 `DenseMoveLoopAsync` 5Hz 发包的异常，或统一压测档位），避免压测脚本自身制造失真的 `1,061 Move/s` 回包风暴。

---

## 四、目标指标可达性与物理限制诚实评估

| 指标 | 当前 C 组 | 目标值 | 仅靠服务端代码优化（不动 2.6Mbps 限速）的可达性评估 |
|---|---:|---:|---|
| 游戏出口平均带宽 | `2.555 Mbps` | `<= 2.3 Mbps` | **有条件可达**：若仅优化 P0-02/P0-04/P0-01，因 `MoveRsp` 仍占 `1.20 Mbps`，出口仍在 `2.45–2.55 Mbps` 附近；**需叠加 P0-05（减少小包头/协同精简 MOVE 或核实压测端移动频率）** 方可稳降至 `<= 2.3 Mbps`。 |
| 游戏队列丢包率 | `1.699%` | `< 0.3%` | **可达**：出口降至 `<= 2.3 Mbps` 且消除 P0-02 1000ms 窗口突发后，`htb 1:10` 不再持续积压 145 包，`fq_codel` 丢包可大幅下降至 `< 0.3%`。 |
| TCP 重传比例 | `0.713%` | `< 0.2%` | **部分取决于公网**：本机 qdisc 引发的重传可随丢包率降至 `< 0.1–0.2%`，但公网链路固有抖动（如 C 组额外 0.15~0.2%）不受服务端控制。 |
| 近距待发 P99 | `828 ms` | `< 300 ms` | **可达**：P0-01 恢复真近远分层 + P0-02 替换 1000ms 固定窗口为平滑令牌桶 + P0-05 回收协议头带宽后，近层实体不再遭遇 800ms 窗口饥饿，理论上可压至 `200–300ms`。 |
| AOI 最老批平均年龄 | `50.84 ms` | `< 30 ms` | **可达**：调整 P1-03 `AoiLaneHoldMs` / `early_batches` 并行发 Gateway RPC 后可直接达标。 |
| 串行等待 > 20ms 比例 | `3.293%` | `< 0.5%` | **高度可达**：P1-02 战斗输出与 `MapMailbox` 解耦（+ `COMBAT_BATCH_PUSH`）+ P1-01 增分片后，预期可直接压降至 `< 0.2%`。 |
| 战斗关键消息发送失败 | 历史 `18` 次 | `0` | **高度可达**：P0-04 消除 `8KB normal_cap` vs `16KB MOVE` 水位倒挂后，同类拥塞丢弃可降至 `0`。 |
| 机器人战斗覆盖率 | `~75%`（登出 `86–92%`） | `>= 95%` | **高度可达**：P1-06 修复 `no_target` 搜怪与靠近怪区巡逻后，预期可达到 `>= 95%`。 |
| 磁盘使用率 | `88%` | `< 75%` | **立即可达**：经您审批清理候选大文件 + 压缩归档日志后可降至 `~72%`。 |
| 整机 CPU | `28.23%` | `< 50%` | **已达标并保有充足余量**。 |

> 注：以上预期均为基于源码与历史数据的理论分析，**在未执行新一轮真实压测前，不宣称已获得任何线上性能收益**。

---

## 五、推荐分步实施顺序与待确认清单

### 5.1 推荐执行顺序（每步单一目标、独立 commit、串行全门禁验证）
1. **Step 1（P0-01）**：修复 AOI 近远距分层（从权威回包维护观察者坐标 + 版本/切图/重连隔离 + 分层统计 + 10 项全覆盖单测）。
2. **Step 2（P0-04）**：修复单连接 `8KB normal_cap` 与 `16KB MOVE` 水位倒挂 + 失败子原因可观测性 + 单测。
3. **Step 3（P0-02A）**：先补齐 MOVE 预算与调度细分观测指标（无行为变化）。
4. **Step 4（P0-02B）**：替换 1000ms 固定翻滚窗口为连续平滑令牌桶 + 跨窗控制帧抵扣 + 精准唤醒计算 + 虚拟时钟预算守恒/突发/公平性单测。
5. **Step 5（P1-01 + P1-02）**：`PlayerSerialQueue` 分片数优化 + 战斗输出解耦至有界保序 `CombatPushQueue`（严格保留可靠事件、顺序、停服排空与资产事务语义）+ 单测。
6. **Step 6（P1-04）**：安全坐标去冗余 `SELECT`（`expected_version==0` 单条原子 UPSERT）+ 相对已落盘坐标去重脏标记 + 单测（严格保持 2s 最小间隔与所有强制保存点）。
7. **Step 7（P0-05 / P1-03）**：按您确认的协议兼容边界实施小包降头（`TrySendSmallPush` / 帧合写 / 协议协同精简方案）与 AOI 发布队列参数微调。
8. **Step 8（P1-06）**：先备份 `FirstFPS` 未提交改动，仅修改 `LoadTest/` 压测端搜怪与观测指标并独立验证。
9. **Step 9（P1-05）**：按您审批的磁盘清理清单执行清理与日志轮转治理。

### 5.2 集中待确认事项（进入第二阶段前请您拍板）
1. **P0-01（AOI 分层修复）**：是否同意通过 `TcpReplySink` 权威回包（`EnterMapRsp / MoveRsp / FullStateSnapshotRsp / RespawnRsp`）更新 Gateway 观察者坐标并在切图/重连时清理？
2. **P0-02（预算窗口模型变更）**：是否同意将 1000ms 固定翻滚窗口改造为**连续平滑令牌桶**（总速率严格守恒、突发上限 250ms、控制帧跨窗抵扣 + MOVE 20% 独立保底桶）？
3. **P0-04（单连接水位治理）**：是否同意消除 `8KB normal_cap` vs `16KB MOVE` 水位倒挂（MOVE 提前在 8KB 停放让路，普通战斗推送允许至 16KB 并在缓冲满时优先清理未进内核的旧 MOVE 帧）？
4. **P0-05（移动与小包降成本策略）**：
   - 是否允许在后续验证中开启已有开关 `LUNASERVER_PUSH_BATCH_SMALL=1`（同连接 1ms `TCP_CORK` 合并小战斗推送）？
   - 是否需要我们同步出具**服务端 + Unity 客户端协同协议精简设计**（`FillMoveSnapshot` 省略静态名字/未变血量）？
5. **P1-02（高风险：战斗输出解耦）**：是否同意将 `EmitCombatOutput()` 非资产推送从 `MapMailbox` 拆出至按 `map_instance_id` 保序的有界异步 `CombatPushQueue`（保留可靠事件不丢与停服排空）？以及是否同意默认/后续开启 `LUNASERVER_COMBAT_BATCH_PUSH=1`？
6. **P1-04（安全坐标优化）**：是否同意在 `expected_version == 0` 时去掉前置 `SELECT` 改为单条原子 `UPSERT`，并在坐标相对“上次已落盘位置”未变化时跳过 `dirty`（不改变 2s 最小保存周期及进图/离图/登出/停服强制保存）？
7. **P1-05（磁盘清理授权）**：是否同意在后续步骤清理以下候选文件以将磁盘从 88% 降至 ~72%：
   - `/root/project/linuxp.zip`（2.7 GB）
   - `/root/project/projects/LunaFramework/log/*.2026121*` 历史归档压缩或清理（~1.0 GB）
   - `/var/log/journal` 缩容至 200MB（~0.9 GB）
   - `/tmp` 下历史 `luna-verify-*` / 旧临时文件（保留本次 A/B/C 样本目录）
   - 是否保留 `/root/project/projects/LunaFramework/build/test`（5.1 GB）或按需清理？
8. **P1-06（FirstFPS 压测端）**：是否同意在备份现有未提交改动后，优化 `LoadTestBot.cs` 默认自动扩圈搜怪与向刷怪区移动（严禁改正式客户端玩法）？
