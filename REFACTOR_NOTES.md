# 零行为变更整理 — 记录

功能已冻结。本文件只记录基线与各阶段整理结果；不声称“已验证行为不变”，只写“编译通过且现有测试结果与基线一致”（或如实写差异）。

仓库：
- 服务端：`/root/project/projects/LunaFramework`
- 客户端：`/root/project/projects/luna-main`（GameMesh）

---

## 阶段 0：基线（2026-11-25，不改代码）

### 构建命令

```bash
# 服务端（Debug；scripts/build.sh 按 MemAvailable 自动限 -j，可用 LUNASERVER_JOBS 覆盖）
./scripts/build.sh Debug

# 单元测试入口（set -e，遇失败立即退出）
./scripts/test_unit.sh
```

本机为记录基线额外使用过：`LUNASERVER_JOBS=1 ./scripts/build.sh Debug`；以及对单个 CMake target 的 `make <target> -j1`。

### `./scripts/build.sh Debug` 结果：**FAIL**

- CMake configure/generate：**OK**
- 链接 `test/player_mail_send_test`：**FAIL**
  - `runtime/AoiStrip.h` 引用 `gameproto::DecodeOneFrameFrom` / `gameproto::EncodeFrame` 未解析（`undefined reference`）
  - 导致 `gmake: *** [all] Error 2`，全量 `all` 目标失败
- 阶段 0 **未修复**该链接错误（禁止为“全绿”改测试/CMake）
- 单独构建本阶段关心的 AOI/admission 等 target（以及 `test_unit.sh` 所列绝大多数单测二进制）可通过；业务可执行文件 target 包括 `gateway` / `session` / `gamedb` / `globalservice` 等（`make help` 可见）

### `./scripts/test_unit.sh` 结果：**FAIL（exit 1）**

按脚本顺序，在 `map_runtime_aoi_test` 处失败后立刻退出；其后用例在脚本路径下 **未执行**。

脚本内已跑到的结果：

| 用例 | 结果 |
|------|------|
| reactor_unit_test | PASS |
| message_route_test | PASS |
| map_placement_test | PASS |
| map_static_data_test | PASS |
| map_runtime_aoi_test | **FAIL**（`FAIL: AOI position walks toward the destination`，`FAIL count=1`） |

说明：初次跑脚本时若缺 `map_static_data_test` 二进制会先报 `ERROR missing binary`；补编后仍停在 `map_runtime_aoi_test`。

### 指定 AOI / 登录相关测试（单独执行）

| 用例 | 结果 | 备注 |
|------|------|------|
| aoi_present_slice_test | PASS | |
| aoi_leave_slot_test | PASS | |
| aoi_extrapolate_tick_test | PASS | |
| map_runtime_aoi_test | **FAIL** | 同上 |
| reconnect_transaction_test | PASS | 不在 `test_unit.sh` 列表中，单独执行 |
| login_admission_test | PASS | 需单独 `make login_admission_test`；全量 `all` 失败时未必已产出 |

### 在已知失败之后强制续跑 `test_unit.sh` 其余二进制（仅基线补充，非脚本正式结果）

对 `map_runtime_aoi_test` 之后、且不依赖 `protocol_compat_test` 额外参数的 target 逐个执行：

- **PASS：40**
- **FAIL：4**
  - `leave_pending_audit_test`（日志含 `FAIL: ack counted` / `enter-ack setup` 等）
  - `aoi200_subscription_test`（`FAIL count=1`；末尾仍有部分子项 PASS）
  - `auth_session_boundary_test`（`1 failures`）
  - `phase2_transfer_snapshot_test`（`fails=1`）
- **未在本补充跑中执行**：`protocol_compat_test`（需 published descriptor 参数，由脚本后半段驱动）、`export_unity_protocol` 稳定性校验、`check_luna_protocol_contract.sh`、`monitor_promql_test`（脚本内：prometheus :9090 未 ready 则 NOT_RUN）

后续阶段对比时：
1. 以 **`test_unit.sh` 正式路径**为准（当前基线：在 `map_runtime_aoi_test` 失败退出）；
2. 上表 4 个补充失败与指定 AOI 列表一并视为**已知基线失败**，整理后应保持同样失败，**不要修**。

### 客户端 Tests/EditMode

- 路径：`luna-main/Assets/GameMesh/Tests/EditMode/`
  - `AoiMapMailProtocolTests.cs`（约 23 个 `[Test]`）
  - `ConnectionAndPushTests.cs`（约 12 个 `[Test]`）
- 本环境 **无 Unity / unity-editor 可执行文件** → EditMode：**NOT RUN**
- 未改任何客户端代码；后续阶段有 Unity 环境后再补跑并回填本节。

### 行数最多的 15 个手写源文件

排除 `*.pb.h` / `*.pb.cc`、build/、Library/ 等；服务端+客户端合并排序。

| 行数 | 侧 | 路径 |
|------|----|------|
| 3633 | server | game/GameLogic.cpp |
| 3582 | client | Assets/GameMesh/Runtime/Bootstrap/GameMeshClient.cs |
| 3235 | server | client/game_tcp_e2e_client.cpp |
| 3230 | server | game/PlacementStore.cpp |
| 2946 | server | game/SessionStore.cpp |
| 2898 | server | runtime/MapRuntime.cpp |
| 2163 | server | game/GameTcpGateway.cpp |
| 1812 | server | game/MailService.cpp |
| 1572 | server | runtime/AoiEvidence.cpp |
| 1474 | server | runtime/brpc/GatewayEnterMapOrchestrator.cpp |
| 1456 | client | Assets/GameMesh/Runtime/Player/GameMeshWorldBinder.cs |
| 1261 | server | db/FriendStore.cpp |
| 1212 | server | tcp/TcpConnection.cpp |
| 1095 | server | game/FriendService.cpp |
| 1056 | server | test/gamedb_mail_claim_test.cpp |

阶段 1 目标文件当前行数备忘：

| 文件 | 行数 | 备注 |
|------|------|------|
| runtime/MapRuntime.cpp | 2898 | 待拆 |
| game/GameTcpGateway.cpp | 2163 | 待拆 |
| Assets/.../GameMeshClient.cs | 3582 | 待 partial 拆 |
| apps/ServerBootstrap.cpp | 313 | 已大量拆到 `apps/bootstrap/*.cpp`；是否再拆待阶段 1 确认 |

### 最长的 20 个函数（启发式：定义行到匹配 `}`；含自由函数；排除 `main` / 生成 pb）

| 行数 | 函数 | 位置 |
|------|------|------|
| 795 | GameTcpGateway::OnMessage | game/GameTcpGateway.cpp:1369 |
| 740 | OpsMetrics::PrometheusText | runtime/OpsMetrics.cpp:94 |
| 534 | GameLogic::HandleEnterMap | game/GameLogic.cpp:2144 |
| 447 | BootstrapStartRoleServices | apps/bootstrap/StartRoles.cpp:54 |
| 375 | OrchestrateGatewayEnterMap | runtime/brpc/GatewayEnterMapOrchestrator.cpp:224 |
| 373 | MapRuntime::AdvancePresented | runtime/MapRuntime.cpp:171 |
| 356 | AsyncMysqlGameDbRepository::DoClaimMail | db/AsyncMysqlGameDbRepository.cpp:243 |
| 329 | GameDbAssetStore::ApplyMutation | db/GameDbAssetStore.cpp:382 |
| 316 | OrchestrateGatewayReconnect | runtime/brpc/GatewayLoginOrchestrator.cpp:336 |
| 240 | HttpContext::ParaseRequest | http/HttpContext.cpp:38 |
| 236 | FriendStore::Apply | db/FriendStore.cpp:496 |
| 235 | MapRuntime::Move | runtime/MapRuntime.cpp:2046 |
| 224 | OrchestrateGatewayInteractPortal | runtime/brpc/GatewayEnterMapOrchestrator.cpp:1212 |
| 219 | GameDbAssetStore::SaveSnapshot | db/GameDbAssetStore.cpp:712 |
| 218 | GameLogic::Handle | game/GameLogic.cpp:3416 |
| 216 | OrchestrateGatewayLogin | runtime/brpc/GatewayLoginOrchestrator.cpp:81 |
| 211 | GameTcpGateway::Run | game/GameTcpGateway.cpp:1156 |
| 196 | GameMeshClient.EnterMapAsync | GameMeshClient.cs:1067 |
| 187 | MailService::Deliver | game/MailService.cpp:333 |
| 183 | MailService::BeginHandleMailBatchClaimAsync | game/MailService.cpp:1015 |

阶段 2 重点函数当前长度（供后续对照）：

| 行数 | 函数 |
|------|------|
| 235 | MapRuntime::Move |
| 316 | OrchestrateGatewayReconnect |
| 216 | OrchestrateGatewayLogin |
| 126 | OrchestrateGatewayLogout |
| 140 | GameMeshClient.ReconnectAsync |
| 114 | GameMeshClient.LoginAsync |

### 阶段 0 改动文件

- **无业务/测试代码改动**
- 仅新增本文件：`REFACTOR_NOTES.md`

### 待确认（阶段 0 起）

1. **ParkForGrace**：~~仅有定义无调用~~ → **阶段 4 已删除**（见阶段 4；文档 `docs/perf_audit/36_*`、`37_*` 仍有历史叙述，未改文档）。
2. **ServerBootstrap.cpp（313 行）**：~~阶段 1 是否再拆~~ → **已关闭**：视为已拆完（见阶段 1）。
3. **全量 build 的 `player_mail_send_test` 链接失败**：是否算历史债/CMake 漏链；阶段 0–5 **不修**，只要求整理不扩大失败面。
4. **函数行数启发式**：多行签名/宏/头文件内联可能导致遗漏或偏差；阶段 2 以人工打开文件为准。

### 阶段 0 未改及原因

- 未修任何失败测试 / 链接错误（基线如实记录）。
- 未跑 Unity EditMode（无编辑器）。
- 未开始拆文件或提取函数（等待“现在做阶段 N”）。

---

## 阶段 1：拆大文件（仅搬迁，2026-11-25）

### 做了什么

1. **`runtime/MapRuntime.cpp`**（commit `e342c10`）
   - 新增：`MapRuntimeInternal.{h,cpp}`、`MapRuntimePresent.cpp`、`MapRuntimeMove.cpp`、`MapRuntimeEnterLeave.cpp`、`MapRuntimeAoiPending.cpp`
   - 公开 `MapRuntime.h` 未改；函数签名未改；匿名命名空间辅助迁到 `map_runtime_internal`
   - CMake：`MAP_RUNTIME_SRCS`，原 `runtime/MapRuntime.cpp` 引用处替换
   - 行数：原 2898 → 主文件约 1165 + 各职责文件

2. **`game/GameTcpGateway.cpp`**（commit `18d522c`）
   - 新增：`GameTcpGatewayInternal.{h,cpp}`、`GameTcpGatewayOnMessage.cpp`
   - 公开 `GameTcpGateway.h` 未改；原匿名命名空间迁到 `game_tcp_gateway_internal`；`OnMessage` 单独 TU
   - CMake：`GAME_TCP_GATEWAY_SRCS`
   - 行数：原 2163 → 主文件约 342 + Internal ~1110 + OnMessage ~887

3. **`apps/ServerBootstrap.cpp`**
   - **未再拆**。当前 313 行，进程角色逻辑已在 `apps/bootstrap/`（StartRoles/StartDeps/GameTcpStart 等）。
   - 关闭阶段 0 待确认项 2：视为已拆完。

4. **客户端 `GameMeshClient.cs`**（路径 `luna-main/...`，该树无 git）
   - `sealed class` → `sealed partial class`（类名/公共 API 不变）
   - 新增：`GameMeshClient.Auth.cs`、`GameMeshClient.Map.cs`、`GameMeshClient.Reconnect.cs` 及对应 `.meta`（新 GUID）
   - **未**为原 `GameMeshClient.cs`  invent `.meta`（本树原先无任何 `.meta`；避免与完整 Unity 工程已有 GUID 冲突）
   - EditMode：**仍 NOT RUN**（无 Unity）

### 编译与测试（对照基线）

- `lunaserver_core` / `gateway`：编译通过
- 指定/续跑对照：
  - `map_runtime_aoi_test` FAIL（与基线同）
  - `aoi_present_slice_test` / `aoi_leave_slot_test` / `aoi_extrapolate_tick_test` / `reconnect_transaction_test` / `login_admission_test` PASS
  - `leave_pending_audit_test` / `aoi200_subscription_test` FAIL（与基线同；完整 FAIL 列表长于阶段 0 摘录，属同一失败用例）
  - `phase1_gateway_boundary_test` / `gateway_logout_policy_test` PASS
- 全量 `build.sh Debug` 仍因基线 `player_mail_send_test` 链接失败而失败（未修）
- **未声称行为不变**；仅：编译通过且现有测试结果与基线一致

### 行数变化（手写源，约）

| 文件 | 阶段0 | 阶段1后 |
|------|-------|---------|
| runtime/MapRuntime.cpp | 2898 | ~1165（+5 个伴生 .cpp/.h） |
| game/GameTcpGateway.cpp | 2163 | ~342（+Internal/OnMessage） |
| apps/ServerBootstrap.cpp | 313 | 313（未改） |
| GameMeshClient.cs | 3582 | ~1616（+Auth/Map/Reconnect partial） |

### 阶段 1 未改及原因

- 未提取长函数（属阶段 2）
- 未改协议/环境变量/指标/锁顺序
- 未修基线失败测试与 `player_mail_send_test` 链接
- ServerBootstrap 不再拆（已拆到 bootstrap/）
- 客户端无 Unity，未跑 EditMode

### 待确认（追加）

5. **luna-main 无 git / 无既有 .meta**：partial 拆分仅落在该工作树；合入完整 Unity 工程时需自行对齐 GUID，勿覆盖工程内已有 `GameMeshClient.cs.meta`。
6. **GameTcpGatewayInternal 仍偏大（~1100 行）**：MOVE 合并与 Bind 可再拆，留待需要时单独 commit（阶段 1 已达“按职责拆开 OnMessage/生命周期”）。

---

## 阶段 2：长函数提取（2026-11-25）

零行为：只拆私有/文件内步骤函数，不改锁范围、调用顺序、错误码、协议与配置默认值。

### 原函数 → 新函数

#### `MapRuntime::Move` / `AllowMoveAoi`（commit `1d52416`）

| 原 | 新 |
|----|----|
| `MapRuntime::AllowMoveAoi` | `AllowMoveAoiByExtrapolation`、`AllowMoveAoiByInterval` |
| `MapRuntime::Move` | `ResolveMoveDestination`、`ApplyAcceptedMovePose`、`EvaluateMembershipStable`、`PublishMoveAoiEvents`（经 `MoveWork`） |

入口行数：Move ~235 → ~66；AllowMoveAoi → ~16（调度）。

#### `OrchestrateGatewayLogin` / `Reconnect` / `Logout`（commit `221bfb8`）

| 原 | 新 |
|----|----|
| `OrchestrateGatewayLogin` | `FailLoginRsp`、`BuildAuthLoginRequest`、`BuildAcquireSessionRequest`、`FillRestorePreviousRequest`、`RollbackAcquiredSession`、`BuildLoginBindRequest`、`NotifyLoginSessionReplaced`、`ApplyLoginRouteOut`、`FillLoginSuccessBody` |
| `OrchestrateGatewayReconnect` | `FailReconnectRsp`、`BuildPrepareReconnectRequest`、`AbortReconnectCandidate`、`BuildReconnectBindRequest`、`ApplyReconnectRouteOut`、`FillReconnectSuccessBody`、`CollectReconnectReplay`、`EnqueueReconnectReplayPayloads`、`ExportAndEnqueueFullSnapshot` |
| `OrchestrateGatewayLogout` | `LogoutUnbindLogic`、`LogoutSession` |

入口行数：Login ~216 → ~90；Reconnect ~316 → ~111；Logout ~126 → ~72。

#### `GameMeshClient.LoginAsync` / `ReconnectAsync`（luna-main，无 git）

| 原 | 新 |
|----|----|
| `LoginAsync(string)` | `CanSkipLoginAsAlreadyAuthenticated`、`SkipLoginBecauseAlreadyAuthenticatedAsync`、`BuildLoginRequest`、`ApplyAcceptedLoginAsync` |
| `ReconnectAsync` | `BeginReconnectAttemptOrGiveUp`、`ArmReconnectBackoffAndStatus`、`BuildReconnectRequest`、`TryHandleReconnectFailure`、`ApplyStayOnMapAfterReconnectAsync`、`FinishReconnectSuccess` |

入口行数：LoginAsync ~114 → ~55；ReconnectAsync ~140 → ~47。EditMode：**仍 NOT RUN**（无 Unity）。

### 编译与测试（对照基线）

- `lunaserver_core` / `gateway`：编译通过
- `map_runtime_aoi_test` FAIL（与基线同）；`aoi_present_slice_test` / `aoi_leave_slot_test` / `aoi_extrapolate_tick_test` PASS
- `login_admission_test` / `reconnect_transaction_test` / `gateway_logout_policy_test` / `phase1_gateway_boundary_test` PASS

### 阶段 2 未改及原因

- 未改协议 / 环境变量 / 指标 / 锁顺序 / 配置默认
- 未修基线失败用例
- 未提取其它超长函数（EnterMap / OnMessage / AdvancePresented 等）；本阶段聚焦笔记中的重点函数
- 客户端无 Unity，未跑 EditMode

---

## 阶段 3：配置与开关集中（2026-11-25）

以 `MoveSendConfig.h` 为样板：抽出公共解析到 `EnvConfig.h`，按域归集 `getenv`，每个开关注释名字/默认/作用/是否实验性。**名字与默认值未改。**

### 新增 / 调整的配置头

| 文件 | 范围 |
|------|------|
| `runtime/EnvConfig.h` | `EnvBoundedInt` / `MoveEnvInt` / `EnvFlagExact1` / `EnvFlagDefaultOn` / `EnvFlagTruthy` / `EnvRaw` |
| `runtime/MoveSendConfig.h` | 改为依赖 EnvConfig；补齐开关注释 |
| `runtime/ProcessEnvConfig.h` | INSTANCE_ID / REDIS_PREFIX / ADVERTISE_HOST / RUN_DIR / SCHEMA / BUILD / TOKEN 等 |
| `runtime/AoiTraceConfig.h` | AOI_TRACE* |
| `runtime/SessionTimingConfig.h` | SESSION_GRACE / REPLACE_GRACE / KICK_NOTIFY_GRACE |
| `runtime/NetIoEnvConfig.h` | SENDBUF_V2 / READ_* / CONNECT_RATE / MAP_LINE_SYNC / EGRESS_BUDGET / FORBID_MYSQL / REDIS_CMD_TIMEOUT 等 |
| `runtime/LoginAdmissionConfig.h` | LOGIN_*_INFLIGHT |
| `runtime/FailpointEnvConfig.h` | FAILPOINT_* |
| `game/GameLogicEnvConfig.h` | SNAPSHOT_AOI / SAFE_POS / CHAT_* / NAME_QUERY_* |
| `runtime/FriendEnvConfig.h`（阶段 5 自 game/ 迁入） | FRIEND_* 上限与 presence / rate |
| `apps/bootstrap/BootstrapEnvConfig.h` | HTTP_BIND / DRAIN / DISCOVERY_POLL / PLACEMENT_* / ASAN_CRASH |
| `log/LogEnvConfig.h` | LOG_JSON（不依赖 runtime，避免 log→runtime） |

`FormalMode.h` / `HttpAdminAccess.h` / `BindAddressPolicy.h` 本身已是集中入口，本阶段未改语义；`CommandPolicy::AllowUnsafeDebugCommands` 改为调用 `AllowUnsafeDebugCommandsEnv()`。

### 主要改动调用点

GatewayIdentity / PeriodicTasks / ServerBootstrap / GracefulShutdown / StartRoles / AdminHttpRouter、GameLogic / FriendService / FriendStore / SessionStore、AoiEvidence / GatewayPushServer / TcpConnection / ProtoFraming / ConnectionPool / RedisClient / Logging 等：`getenv` 改为对应 accessor。

### 定义了但从未读取（仅记录，未删除）

| 项 | 说明 |
|----|------|
| `LUNASERVER_FAR_MOVE_INTERVAL_MS` | 环境变量无读取者；accessor `FarMoveIntervalMs` 已在阶段 4 删除 |
| `LUNASERVER_AOI_V2_RECONCILE` / `_SEC` / `_VISIBLE_CAP` | 设计文档预留；代码未实现读取 |
| `LUNASERVER_EXTRAP_ERROR_M` | 文档旧名；代码实际读 `LUNASERVER_EXTRAP_ERROR_CM` |
| `LUNASERVER_FRIEND_BLOCK_MAX` | 文档名；代码读 `LUNASERVER_FRIEND_BLOCK_MAX_COUNT` |
| `LUNASERVER_FRIEND_REQUEST_*` 以外文档别名 | 以 FriendEnvConfig / FriendStore 实际名字为准 |

`ReadPauseHighPercent` / `ReadPauseLowPercent` **有**间接调用（`ReplyQueueHigh` / `ReplyQueueLow`），不算未读。

### 仍直接 `getenv` 的少数点（有意保留）

- `runtime/brpc/GameLogicBrpcServer.cpp`：`LUNASERVER_FORMAL` 仅认 `1`/`true`（比 `FormalModeEnabled` 更窄），未强行合并以免改变行为
- `runtime/ProtocolHandshake.cpp`：`EnvU32(name, …)` 通用辅助仍 `getenv(name)`
- `db/GameDbAssetStore.cpp`：failpoint 按参数名动态 `getenv(env)`
- `client/` / `test/` 工具与 E2E 客户端：未迁

### 编译与测试（对照基线）

- `lunaserver_core` / `gateway`：编译通过
- `map_runtime_aoi_test` FAIL（与基线同）
- `aoi_present_slice_test` / `aoi_leave_slot_test` / `aoi_extrapolate_tick_test` / `login_admission_test` / `reconnect_transaction_test` / `gateway_logout_policy_test` / `phase1_gateway_boundary_test` PASS

### 阶段 3 未改及原因

- 未改任何环境变量名或默认值
- 未删除“定义未读”开关
- 未修基线失败测试
- 未改协议 / 指标 / 锁顺序

---

## 阶段 4：命名、注释、死代码（2026-11-25）

### 死代码删除（先全仓搜索再删）

| 删除项 | 搜索方式 | 结果 |
|--------|----------|------|
| `PlacementStore::ParkForGrace` + `kLuaParkForGrace` | `rg ParkForGrace` 于 LunaFramework + luna-main（排除 `.deps`/`build*`）；含 `scripts/`/`test/`/`*.cs` | 仅 `PlacementStore.h/.cpp` 声明与定义；文档有叙述未改 |
| `FarMoveIntervalMs()` | `rg FarMoveIntervalMs` 同范围 | 仅 `MoveSendConfig.h` 定义；文档仍提该名 |

保留：`ResumeParked`（`GameLogicServiceImpl` 有调用）；`LUNASERVER_FAR_MOVE_INTERVAL_MS` 环境变量名本身（仍无读取者，见阶段 3 未读表）。

### 注释

- 去掉整理过程残留的「阶段 2/3：…」过程注（MapRuntime / Orchestrator / *EnvConfig / OpsMetrics / 客户端 Auth·Reconnect）。
- **保留**设计取舍注释（如 `MapRuntimeMove` 中 `dist>=8` 整段接受无短步速度缩短的原因）。
- 未批量改写迁移路线图里的「阶段 N」产品文档式头注释（`ITransport` / `MapPlacement` 等），以免与整理阶段编号混淆且仍有历史含义。

### 命名 / 风格

- `GameTcpGateway.cpp`：去掉重复 `#include <atomic>`。
- 未批量重命名对外 API / GameMesh 前缀。

### 编译与测试（对照基线）

- `lunaserver_core` / `gateway`：编译通过
- `map_runtime_aoi_test` FAIL（与基线同）
- `aoi_present_slice_test` / `aoi_leave_slot_test` / `aoi_extrapolate_tick_test` / `login_admission_test` / `reconnect_transaction_test` / `placement_store_test` PASS

### 阶段 4 未改及原因

- 未删文档中的 ParkForGrace 叙述（历史审计）
- 未改协议 / 环境变量名 / 指标 / 锁顺序
- 未修基线失败测试
- 有疑问的其它「看似未用」符号未删（例如仅头文件内互调用的 `ReadPause*Percent`）

### 待确认（追加）

7. **`GameLogicForward`**：正式路径注释写「不再走 Forward」，但仍在 `GameLogicBrpcServer` 注册；是否可删留给后续单独确认（阶段 5 不改类层次，未删）。

---

## 阶段 5：模块边界（2026-11-25）

只做「减少 include / 前置声明 / 配置头下沉」；不调整类层次。

### 反向依赖修复

| 原问题 | 改动 |
|--------|------|
| `db` → `game`（`FriendEnvConfig.h`） | `FriendEnvConfig.h` 迁到 `runtime/`（db/game 共用） |
| `redis` → `runtime`（`RedisCmdTimeoutMsFromEnv`） | 新建 `redis/RedisEnvConfig.h`，从 `NetIoEnvConfig` 挪出 |
| `db` → `runtime`（`ForbidMysqlFromEnv`） | 新建 `db/DbEnvConfig.h`，从 `NetIoEnvConfig` 挪出 |

### 头文件减负

| 文件 | 改动 |
|------|------|
| `runtime/MapLineTypes.h`（新） | 抽出 `MapLineInfo` / `MapDungeonInfo` |
| `runtime/MapLineView.h` | 不再 include 整份 `PlacementStore.h`；`.cpp` 再包含 |
| `game/PlacementStore.h` | include `MapLineTypes.h`，去掉内联结构体定义 |
| `runtime/MessageRoute.h` | 前置声明 `game::GameRequest`，`game.pb.h` 移到 `.cpp` |

### 仍保留的跨层耦合（本阶段不改）

- `runtime` → `game`：编排/AOI/协议大量依赖（改类层次超出范围）
- `tcp` → `runtime`：`TcpConnection` 值成员 `SendBufV2`、以及 `MoveSendConfig`/`AoiStrip`（改布局有行为风险）
- `db` → `game`：`AsyncMysqlGameDbRepository`→`MailStore`/`MailTypes`；`PlayerItemPersistQueue`→`SessionStore`；`BrpcGameDbRepository.h`→`game.pb.h`
- `db` → `runtime`：`IGameDbRepository` / `gamedb.pb` / NATS 等仓储接口仍在 runtime
- `GameLogicForward`：见待确认项 7

### 编译与测试（对照基线）

- `lunaserver_core` / `gateway`：编译通过
- `message_route_test` / `map_line_test` / `formal_mysql_boundary_test` / `placement_store_test` / `login_admission_test` / `reconnect_transaction_test` / AOI present·leave·extrap PASS
- `map_runtime_aoi_test` FAIL（与基线同）

### 阶段 5 未改及原因

- 未调整类层次 / 未删 GameLogicForward
- 未改协议 / 环境变量名 / 指标 / 锁顺序
- 未修基线失败测试

---

## 长函数拆分（2026-11-25，零行为）

在阶段 0–5 冻结约束下，按「抽出独立分支 / 保留调用顺序」压缩 >200 行函数；不改协议、指标语义、锁顺序。

### 已拆（核心路径）

| 原函数 | 约行数 → | 主要抽出 |
|--------|----------|----------|
| `GameTcpGateway::OnMessage` | 787 → ~199 | Hello/Heartbeat/Auth/PushAck/地图编排/`DecodeAndCapInboundFrames` |
| `GameLogic::HandleEnterMap` | 494 → ~125 | `ResolveEnterMapPlacement` / `EnterMapUpdateRoute` / `EnterMapApplySpawn` |
| `MapRuntime::AdvancePresented` | 373 → ~45 | `SyncPresentedPose` / `AdvancePresentedMap` / `PublishPresentScanStats` |
| `BootstrapStartRoleServices` | 434 → ~35 | 各 `StartRole*` + `ScheduleGatewayDiscovery` |
| `HttpResponseCallback` | 406 → ~11 | `AdminHandle*Routes` 分组 |
| `OpsMetrics::PrometheusText` | 740 → ~8 | `AppendPrometheus{SessionNet,AoiPush,RuntimeMisc}`（输出顺序不变） |

### 有意未拆或仍偏长

- `test/*` 的长 `main`、`client/game_tcp_e2e_client` 命令函数
- `HttpContext::ParaseRequest` 状态机（拆 case 收益低）
- `FriendStore::Apply` / `DoClaimMail` / `AoiEvidenceWritePrometheus`（事务/指标串顺序敏感，留后续）
- `AppendPrometheus*` 各段仍可 >200，但已远小于原单体

### 编译与测试（对照基线）

- `lunaserver_core` / `gateway`：编译通过
- AOI present·leave·extrap / login_admission / reconnect / message_route / map_line / placement / phase1_gateway_boundary / gateway_logout_policy：**PASS**
- `map_runtime_aoi_test`：**FAIL**（与基线同）

---

## 附：去掉 WEBSERVER_ENABLE_* 裁剪（2026-11-25，用户要求可读性）

- 源码删除 `WEBSERVER_ENABLE_{BRPC,REDIS,GAME_PROTOBUF,MYSQL}` 条件编译（当作恒开）；**保留** `WEBSERVER_ENABLE_ROCKSDB`（仍默认 OFF）。
- CMake：四件套必须 ON，否则 FATAL；`ENABLE_BRPC` 默认改为 ON。
- `build.sh` / `test_sanitizers.sh`：不再支持关 brpc/mysql 的 lowlevel 裁剪。
- 依赖 GameLogic 的若干单测改为链接 `lunaserver_core`（含 `player_mail_send_test`，顺带消除基线链接失败）。
- 编译：`gateway` / `phase1_correctness_test` / `aoi_present_slice_test` / `player_mail_send_test` 通过；`map_runtime_aoi_test` 仍 FAIL（与基线同）。

---

## 第二轮 方向 0–6

功能仍冻结。第二轮一次只做一个方向。各方向的记录在下面，收口见文末「第二轮总结」。

### 方向 0：基线（2026-11-30，不改代码）

提交：`9a5dabaf4d9d6be9c24fb4689c36d38d47bc2ffb`（`9a5daba`）。

#### 构建

```bash
LUNASERVER_JOBS=1 ./scripts/build.sh Debug
```

日志：`docs/archive/refactor_logs/baseline/build_debug.log`。

结果：**FAIL（exit 2）**。CMake configure/generate 成功（`schema_sha256=3176fb13…`，`git sha=9a5daba`）。链接 `test/gateway_disconnect_async_test` 失败：

- `GatewayDisconnectAsync::RunDefault` 未解析 `SessionStore::Instance()` / `SessionStore::MarkDisconnected`
- `gmake: *** [all] Error 2`

未修该链接错误。第一轮基线里的 `player_mail_send_test` 链接失败已不在本次 `all` 日志中出现；本次停在另一个目标上。

`all` 失败后，四个仍停在 2026-11-25 18:19 的用例二进制按当前源码补编（不是修链接错误）：

```bash
cmake --build build --target login_admission_test map_line_test placement_store_test gateway_logout_policy_test -j1
```

该命令 **exit 0**。日志：`docs/archive/refactor_logs/baseline/build_named_targets.log`。

`cmake --build build --target help` 全文：`docs/archive/refactor_logs/baseline/cmake_targets_help.txt`（928 行 `...` 目标，含 `all`/`clean`）。`CMakeLists.txt` 1759 行，`add_executable(` 111 处。与任务说明里的约数一致。

#### `./scripts/test_unit.sh`

**FAIL（exit 1）**。日志：`docs/archive/refactor_logs/baseline/test_unit.sh.log`。

`set -e` 在 `map_runtime_aoi_test` 退出。此前：

| 用例 | 结果 |
|------|------|
| reactor_unit_test | PASS |
| message_route_test | PASS |
| map_placement_test | PASS |
| map_static_data_test | PASS |
| map_runtime_aoi_test | **FAIL**（`FAIL: AOI position walks toward the destination`，`FAIL count=1`） |

其后用例（含 `leave_pending_audit_test` 等）脚本没有执行。

#### 单独用例

每个用例的 stdout/stderr 与 exit code 在 `docs/archive/refactor_logs/baseline/<name>.log` 与 `<name>.exit`。超时 240 秒，均未超时。

| 用例 | exit | 结果 |
|------|------|------|
| aoi_present_slice_test | 0 | PASS |
| aoi_leave_slot_test | 0 | PASS |
| aoi_extrapolate_tick_test | 0 | PASS |
| reconnect_transaction_test | 0 | PASS |
| login_admission_test | 0 | PASS（补编后重跑） |
| placement_store_test | 0 | PASS（补编后重跑） |
| message_route_test | 0 | PASS |
| map_line_test | 0 | PASS（补编后重跑） |
| phase1_gateway_boundary_test | 0 | PASS |
| gateway_logout_policy_test | 0 | PASS（补编后重跑） |
| map_runtime_aoi_test | 1 | **FAIL** `AOI position walks toward the destination`，`FAIL count=1` |
| leave_pending_audit_test | 1 | **FAIL** 30 行，含 `FAIL: ack counted`、`FAIL: enter-ack setup`，日志无单独汇总行 |
| aoi200_subscription_test | 1 | **FAIL** `FAIL: AOI200-06 events converge to snapshot`，`FAIL count=1`；其余列出的子项为 PASS |
| auth_session_boundary_test | 1 | **FAIL** `FAIL: Push old session_id rejected`，`1 failures` |
| phase2_transfer_snapshot_test | 1 | **FAIL** `FAIL full snapshot`，`fails=1` |

这五个失败是本轮基线，后面方向只对照输出，不修、不改预期。

#### `/metrics` 样本

| 文件 | 来源 |
|------|------|
| `docs/archive/refactor_logs/baseline/metrics_gateway_8080.txt` | 当时存活的 formal `gateway` pid 4759，`127.0.0.1:8080/metrics`，HTTP 200，约 103550 字节 |
| `docs/archive/refactor_logs/baseline/metrics_gamelogic_8090.txt` | formal `gamelogic` pid 4686，`:8090/metrics`，约 90020 字节 |

两个进程都是 **2026-11-25 18:58** 启动的。磁盘上 `build/test/gateway` 与 `gamelogic` 的 mtime 是当天 22:18，运行中的进程仍是启动时的映像。计数器是进程累计值，**不是**当前 HEAD 的冷启动样本。后面做逐字节对比时，要另起相同初始状态的进程，不要拿这两份和冷启动 diff。

#### 行数与函数跨度（本次扫描）

源文件：`*.c/*.cc/*.cpp/*.h/*.hpp`，排除 `.pb.*`、`.git`、`.deps`、`build`、`learnstl`、`deploy`。任务说明里的约数与实测：

| 说明中的约数 | 实测 |
|--------------|------|
| GameLogic.cpp ≈ 3400 | **3429** |
| SessionStore.cpp ≈ 2900 | **2933** |
| PlacementStore.cpp ≈ 3200 | **3181** |
| MailService.cpp ≈ 1800 | **1800** |
| AoiEvidence.cpp ≈ 1560 | **1560** |
| GatewayEnterMapOrchestrator.cpp ≈ 1470 | **1474** |
| CMakeLists.txt ≈ 1759 | **1759** |

行数最多的 15 个源文件：

| 行数 | 文件 |
|------|------|
| 3429 | game/GameLogic.cpp |
| 3235 | client/game_tcp_e2e_client.cpp |
| 3181 | game/PlacementStore.cpp |
| 2933 | game/SessionStore.cpp |
| 1800 | game/MailService.cpp |
| 1560 | runtime/AoiEvidence.cpp |
| 1474 | runtime/brpc/GatewayEnterMapOrchestrator.cpp |
| 1246 | db/FriendStore.cpp |
| 1206 | tcp/TcpConnection.cpp |
| 1165 | runtime/MapRuntime.cpp |
| 1094 | game/GameTcpGatewayInternal.cpp |
| 1056 | test/gamedb_mail_claim_test.cpp |
| 963 | runtime/brpc/GameLogicServiceImpl.cpp |
| 947 | game/FriendService.cpp |
| 930 | runtime/brpc/SessionServiceImpl.cpp |

最长的 20 个函数：花括号跨度（先去掉注释和字符串），名字取 `(` 前的标识符。嵌套的 `if`/`for` 和 lambda 不计入。这是定位用的扫描，不是编译器 AST。

| 跨度 | 位置 | 名字 |
|------|------|------|
| 876 | test/gamedb_mail_claim_test.cpp:181 | main |
| 550 | test/session_store_test.cpp:25 | main |
| 427 | test/friend_store_test.cpp:56 | main |
| 376 | test/player_serial_async_test.cpp:127 | main |
| 374 | runtime/brpc/GatewayEnterMapOrchestrator.cpp:225 | OrchestrateGatewayEnterMap |
| 368 | runtime/AoiEvidence.cpp:923 | AoiEvidenceWritePrometheus |
| 356 | db/AsyncMysqlGameDbRepository.cpp:243 | AsyncMysqlGameDbRepository::DoClaimMail |
| 338 | test/control_outbox_test.cpp:74 | main |
| 326 | test/map_dungeon_test.cpp:62 | main |
| 322 | client/game_tcp_e2e_client.cpp:1892 | CmdTwoPlayerAoi |
| 313 | db/GameDbAssetStore.cpp:351 | GameDbAssetStore::ApplyMutation |
| 301 | test/placement_store_test.cpp:64 | main |
| 296 | test/map_line_test.cpp:80 | main |
| 280 | runtime/OpsMetrics.cpp:585 | OpsMetrics::AppendPrometheusRuntimeMisc |
| 275 | runtime/OpsMetrics.cpp:102 | OpsMetrics::AppendPrometheusSessionNet |
| 267 | game/GameTcpGatewayInternal.cpp:363 | FlushMoveSlot |
| 241 | test/push_full_snapshot_test.cpp:64 | main |
| 240 | http/HttpContext.cpp:38 | HttpContext::ParaseRequest |
| 236 | db/FriendStore.cpp:481 | FriendStore::Apply |
| 234 | runtime/AoiMoveCoalesceLedger.h:135 | Pick |

第一轮已拆过的 `GameLogic::HandleEnterMap` / `OnMessage` 等不再出现在这 20 名里。

#### 方向 0 自查

- [ ] 编译通过。未通过。`LUNASERVER_JOBS=1 ./scripts/build.sh Debug`，Debug，exit 2，停在 `gateway_disconnect_async_test` 链接。四个指定 target 的补编 exit 0。
- [x] 基线测试结果已记录。本方向就是基线，没有上一轮对照。`test_unit.sh` 在 `map_runtime_aoi_test` 失败退出。上表 10 个指定用例 exit 0。五个已知失败的 FAIL 行已写入对应 log。
- [x] 本方向没有改协议字段、指标名、环境变量名/默认值、锁顺序、日志关键字。无源码 diff。工作区里原有的 `.vscode/settings.json` 改动不属于本方向，不提交。
- [x] 无代码搬迁，`git diff --color-moved` 不适用。
- [x] 没有新增需要进 CMake 的源文件。
- [x] 改动只有 `REFACTOR_NOTES.md` 与 `docs/archive/refactor_logs/baseline/`。源文件行数未变。
- [x] 待确认（本方向不处理）：`gateway_disconnect_async_test` 的 `SessionStore` 未解析符号。`/metrics` 样本来自 11 月 25 日仍在跑的 formal 进程，不能当作 HEAD 冷启动。

#### 没做

没有改代码。没有修任何失败用例。没有重启 formal 集群，没有压测。

### 方向 1a：拆 `GameLogic.cpp`（只搬迁）

`Handle()` 留在 `game/GameLogic.cpp`。方法体按职责搬到：

| 文件 | 内容 |
|------|------|
| `GameLogicAuth.cpp` | Login/Reconnect/Logout/Register/ValidateSession/CheckOnline/BindAuthenticatedPlayer，以及同段的 RequireSessionToken、画像加载、GetSelfProfile |
| `GameLogicAssets.cpp` | 背包、资产同步与重载、Grant/Consume/ReleaseSkill、FlushBag |
| `GameLogicMap.cpp` | EnterMap 及其辅助、InteractPortal/LeaveMap/MapPing/Move/WorldSnapshot/Respawn、安全点与快照 |
| `GameLogicSocial.cpp` | Chat/FriendList/GetPlayerBrief/QueryOnlineState |
| `GameLogicInternal.cpp` | 原匿名命名空间里的 AOI 发布队列，以及 NowMs / placement 校验 / Fill*Snapshot |

`GameLogic.h` 公开接口未改。`GameLogicInternal.h` 只被上述 `GameLogic*.cpp` 包含。

为了跨翻译单元调用，这些函数从匿名命名空间改为 `gamelogic_internal`（函数体未改）：`NowMs`、`FetchAuthorityPlacement`、`ValidateLocalAuthorityWrite`、`FillEntitySnapshot`、`FillMoveSnapshot`、`SessionTokenPlayerId`、`CommandNeedsSessionToken`。AOI 队列状态仍在 `GameLogicInternal.cpp`；`EmitAoi` / `StopAoiPublisher` / `SetAoiHold` 用 using 访问原状态，函数体未改。

`ReleaseSkill` 与进图辅助 `ResolveEnterMapPlacement` / `EnterMapUpdateRoute` 不在任务点名里，分别跟消耗道具和 EnterMap 走，避免把同一匿名命名空间拆散后无法编译。

构建：`cmake --build build --target lunaserver_core -j1` 通过。全量 `all` 仍会在既有的 `gateway_disconnect_async_test` 链接错误上失败，未修。

基线用例重跑：10 个指定用例 exit 0；五个已知失败的 FAIL 行与 `docs/archive/refactor_logs/baseline/` 一致（去掉时间戳后）。`./scripts/test_unit.sh` 仍在 `map_runtime_aoi_test` exit 1。

### 方向 1b：Lua 脚本搬到头文件（只搬迁）

文件作用域的 `const char kLua*` 改为 `constexpr char`，脚本正文用 `R"LUA"` 块逐份对比，与搬之前一致：

| 头文件 | 脚本条数 | 仍留在 cpp 里的 |
|--------|----------|-----------------|
| `game/SessionStoreLua.h` | 18 | 函数内部的短脚本（`get_lua`、`EXISTS`、grace CAS） |
| `game/PlacementStoreLua.h` | 18（文件作用域） | 函数内部的 `kScanOcc` / `kSremPark` / `kScanPres` / 局部 `kLua` / `scan_lua` / `lua`。名字是局部的，搬到头文件必须改名，本轮不动 |

`placement_store_test`、`map_line_test` exit 0。`auth_session_boundary_test` 仍是基线失败 `Push old session_id rejected`。

#### SessionStore / PlacementStore 继续拆的方案（未做）

两者的方法都依赖同一个匿名命名空间里的解析和 key 辅助。再拆翻译单元是安全的，但要先把这些辅助放到 `*Internal`，和 GameLogic 一样。本提交只做了指定的 Lua 搬迁。

建议的下一刀（未改代码）：

- SessionStore：`SessionStoreSession.cpp`（Acquire/Login/Reconnect/Prepare/Commit/Abort/Bind/MarkDisconnected/Kick/Logout/Validate）、`SessionStoreTransfer.cpp`（Begin/Commit/Abort transfer 与路由）、`SessionStorePresence.cpp`（在线集合、好友缓存、配额、Push target）。
- PlacementStore：`PlacementStoreLine.cpp`（ReserveLine/SwitchLine/ListLines/Enqueue/Drain）、`PlacementStoreDungeon.cpp`（Create/Reserve/List/CloseIdle）、`PlacementStoreReconcile.cpp`（ghost occupancy、stale reservation、scan recovery）。

拿不准、先不动：函数内嵌的短 Lua；`SessionStore::Login` / `Reconnect` 里直接拼的脚本。

### 方向 1c：进图编排与邮件（只搬迁）

`GatewayEnterMapOrchestrator.cpp` 留下 EnterMap 与其 Begin。分线、副本、换线、排队、传送门搬到 `GatewayEnterMapScene.cpp`。原匿名辅助函数改为 `gameproto::enter_internal`，声明在 `GatewayEnterMapInternal.h`（只被这两个 cpp 和 Internal.cpp 包含）。函数体未改。

`MailService.cpp` 留下投递、容量、过期扫描。查询/已读/收藏/批量删除在 `MailServiceQuery.cpp`，领取在 `MailServiceClaim.cpp`，玩家发信在 `MailServiceSend.cpp`。原匿名辅助函数改为 `mail_service_internal`。`kInventorySoftCap` 仍是 999999，放到头文件里以便领取翻译单元看见。玩家发信自己的配额匿名函数留在 `MailServiceSend.cpp`。

`AoiEvidence.cpp` 未再拆。`AoiEvidenceFrame.cpp` / `AoiEvidenceVisible.cpp` 已经在库里。`AoiEvidenceWritePrometheus` 和全部计数器在同一匿名状态上，再拆要改这些计数器的链接，列入待确认。

构建：`cmake --build build --target lunaserver_core -j1` 通过。基线 15 个用例的 exit 与 FAIL 行与方向 0 一致。

### 方向 1d：测试目标挪到 `test/CMakeLists.txt`

根 `CMakeLists.txt` 增加 `lunaserver_add_test(name srcs libs)`，`add_subdirectory(test)`。原先的 `add_executable` 与紧随的 `target_link_libraries` 收进这个函数；`target_include_directories`、`target_compile_definitions`、`lunaserver_apply_target_options`、`-faligned-new` 仍写在调用后面。

子目录里的相对路径会指到 `test/`，所以源文件在函数里改成 `${CMAKE_SOURCE_DIR}/...`，include 同样加上项目根。`lunaserver_apply_target_options` 里的 `game`、`runtime`、`rocksdb` 也改成 `${CMAKE_SOURCE_DIR}` 下的绝对路径，从 `test/` 调用时和原来从根目录调用时指到同一目录。

`EXECUTABLE_OUTPUT_PATH` 仍是 `${CMAKE_BINARY_DIR}/test/`。抽查 `map_runtime_aoi_test` 的 `flags.make` 与拆分前一致。`phase2_transfer_snapshot_test` 重编后仍是基线失败 `FAIL full snapshot`。

`cmake --build build --target help`：不含 `/`、也不以 `.o`/`.i`/`.s` 结尾的目标共 118 个，名称和顺序与拆分前一致。顶层 help 不再列出测试源文件的 `.o`/`.i`/`.s` 中间目标，那些规则跟着 `add_subdirectory` 进了 `build/test` 的 Makefile。

### 方向 1 还没做

- SessionStore / PlacementStore 按上面方案再拆方法。
- `AoiEvidenceWritePrometheus` 与匿名计数器拆开（见 1c 待确认）。计数器仍留在原文件；方向 2 只把输出函数按顺序拆成三段。

### 方向 2：抽出顺序不变的步骤（2026-11-30）

| 原函数 | 新函数 | 说明 |
|--------|--------|------|
| `AoiEvidenceWritePrometheus` | `WritePrometheusAcceptCounters` → `WritePrometheusMoveAndLeave` → `WritePrometheusConnSamples` | 同一 cpp，按原输出顺序调用。锁和拷贝仍在第三段里，没有拆开 |
| `GameTcpGateway::Run` 的连接/断线 lambda | `OnGatewayTcpConnected` / `OnGatewayTcpDisconnected` | 函数体原样搬到 `GameTcpGatewayInternal.cpp` |

`egress_frame_metrics_test`、`reply_classify_test`、`stalled_conn_test` exit 0。`leave_pending_audit_test` 的 30 行 FAIL 与方向 0 基线一致。`gateway` 编过。

#### 待确认（这次没拆）

- `DoClaimMail`、`FriendStore::Apply`、`FriendStore::Accept`：回滚、提交和填结果写在一起，拆数据准备会碰到事务边界。
- `HttpContext::ParaseRequest`：按字节的状态机，拆 case 会改状态落点。
- `GameLogic::Handle`、`EnterMapApplySpawn`、`HandleMove`、`HandleGrantItem`、`ExecuteDispatch`、`MapCatalog::LoadDirectory`、三个 `AppendPrometheus*`：仍偏长。中间有锁、局部量和后续输出共用，这次不从中间切开。
- 测试里的长 `main`，以及 `CmdTwoPlayerAoi` / `CmdS3Social` / `CmdS2WorldRecovery`：断言和输出串在一起，这次没提成步骤函数。

### 方向 3：配置开关集中（2026-11-30）

清单：`docs/config_flags.md`。只记录，不改名字和默认值。

改成走 `EnvConfig.h`、且判定与原来相同的：`FormalModeEnabled`、`ExperimentalFeatureEnabled`、`AllowUnsafeDebugCommandsEnv`、`HttpMonitorOpenFromEnv` 用 `EnvFlagTruthy`；半径和出口 kbit 的空串判断用 `EnvNonEmpty`。

没有改：`AdminHttpEnabled`（不认 `TRUE`/`on`）、`AllowPublicBindFromEnv`（不认 `on`）、`GameLogicBrpcServer` 里只认 `1`/`true` 的 `LUNASERVER_FORMAL`、`ProtocolHandshake::EnvU32`、`GameDbAssetStore` 的动态 failpoint。

`lunaserver_core` 编过。基线 15 个用例的 exit 与 FAIL 行与方向 0 一致。`listen_bind_policy_test` 通过。

### 方向 4：删确认无引用的死代码，合并语义相同的辅助（2026-11-30）

搜索方式：`rg` 全库（含测试、CMake、脚本、docs），跳过 `.deps`。有引用或拿不准的不删。

#### 改了什么

- `HttpContext::ParaseRequest` 改为 `ParseRequest`。改名前只有 `http/HttpContext.h`、`http/HttpContext.cpp`、`http/HttpServer.cpp`。枚举 `HttpRequestParaseState` 没改名。
- 去掉两端空格和行尾 `\r`/`\n` 的 Trim，13 处改为调用 `base/ConfigLineTrim.h` 的 `ConfigLineTrim`（11 个 cpp 加 `BrpcSslUtil.h`、`GatewayConfigPath.h`）。`GatewayIdentity.cpp` 行首还去 tab，函数体未改。`social::TrimCopy` 两端都去 tab，未并入。测试里的 Trim 未改。
- `base/TimeNow.h`：`SteadyNowMs`（steady_clock 毫秒）、`WallNowMs`（system_clock 毫秒）。`gamelogic_internal::NowMs`、`GatewayConnGuard`、`ReplyStage`、`HoldNowMs` 转调 steady。`PublicNowMs` 转调 wall。`HealthProbe`、`MapLineSync`、`IServiceRegistry`、`FriendService` 里原来的墙上 `NowMs` 调用改为 `WallNowMs`。`MapRuntime::NowMs` 和 `EvidenceNowMs` 仍先看测试覆盖值，覆盖为空才走 `SteadyNowMs`。
- 删除 `ClusterMonitor.cpp` 末尾 `#if 0` 崩溃样例（123 行）。删后 `TestHandlePrometheusRange`、`TestCppDump`、`RecursiveStackOverflow` 无引用。删除 `HttpContext.cpp` 里 4 行注释掉的 `std::cout`。
- 生产注释里的阶段编号去掉 6 处：`IGameDbRepository.h`、`MapPlacement.h`、`SessionHandle.h`、`ITransport.h`、`GameDbOutbox.h`、`SessionRpcClient.cpp`。分阶段预算、两阶段重连这类设计说明留着。测试和脚本开头的阶段标题没动。
- 注释里明确指 GlobalService 进程的 World，改成 GlobalService：`GameLogic.h`、`FriendService.h`、`MessageRoute.h`、`MessageRoute.cpp`、`SessionRpcClient.h`、`BrpcTransport.h`、`PlayerProfileStore.h`、`BrpcGameDbRepository.h`、`scripts/run_unity_integration_server.sh`。

`using namespace std;`（后面不跟 `::`）全库为 0。`using namespace std::chrono` 仍在，这次不改。

新头文件只有被 cpp 包含，不进 CMake 源列表。`TimeNow.h` 只含 `<chrono>`，`ConfigLineTrim.h` 只含 `<string>`，没有环。

#### 没改及原因

- `GameLogicForward` 仍由 `GameLogicBrpcServer` 注册。`BrpcTransport.cpp` 注释写正式路径不再走 Forward，服务还在，不删。
- `chat.world.v1`、频道字符串 `"world"`、`WorldSnapshot`、`WorldToAoiCell`、`NextWorldChatMessageId` 是协议或坐标，不是进程名。
- 日志 `BrpcTransport: World Channel::Init failed` 是日志关键字，不改。
- `scripts/test_world_snapshot.sh` 和客户端命令 `s2-world-recovery` 被 `scripts/client_ready_gate.sh` 引用，不改名。
- 测试文件和演练脚本里的「阶段 N」是用例说明，不是这次要清的生产过程注释。
- `ParkProbe::Trim` 是连接上的方法，和配置行裁剪不是一回事。
- 本机 Debug 构建没有 `rocksdb_demo_test` 目标，`DemoKvStore.cpp` 的 Trim 转发没有单独编进这次二进制。同写法的另外 12 处已随 `lunaserver_core` 编过。

#### 待确认

- `GameLogicForward` 是否还能从注册表拿掉。
- `test_world_snapshot.sh` / `s2-world-recovery` 若以后只当历史脚本，再决定改名。
- `HttpRequestParaseState` 仍是旧拼写。改枚举名会碰到状态机类型，这次只改了函数。
- `HttpContext::ParseRequest` 的状态机仍不拆（方向 2 的结论）。

#### 检查

- 编译：已有 Debug 构建目录，`cmake --build build --target lunaserver_core -j1` 通过，并编过基线 15 个测试目标。Release 这次没重配。
- 基线：10 个用例 exit 0；五个已知失败的 exit 与去掉时间戳后的 FAIL/OK/PASS 行，和 `docs/archive/refactor_logs/baseline/` 一致。
- `git diff` 检索 `getenv`、`LUNASERVER_`、`lunaserver_.*_total`、`mutex`、`lock_guard`：无匹配行。
- 不是纯搬迁。函数体改成转调，时钟和裁剪的比较逻辑与原来相同；带覆盖值的两个 NowMs 仍先读覆盖。
- 全量 `all` 仍会停在既有的 `gateway_disconnect_async_test` 链接错误，未修。

行数：相对方向 3 末尾 `3542684`，46 个文件，+151 / -322。提交：`e9dc2f1` 改名，`2bbdeab` 与 `c1b73e9` 合并 Trim，`1d7eab6` 时钟，`174462a` 死代码，`070231b` 注释。

### 方向 5：模块边界与依赖（2026-11-30）

只减头文件包含。不改类层次，不搬 `IGameDbRepository`。

#### 头文件

- `GameLogic.h` 不再包含 `MapRuntime.h`。`MapEntity`、`AoiPushBatch` 只在引用参数里出现，改为前置声明。`game.pb.h` 留着：`profiles_` 按值保存 `game::PlayerAttributes`。`IGameDbRepository.h` 留着：`ApplyItemRewardsWithVersion` 的参数是 `std::vector<GameDbGrantedItem>`，元素类型必须完整，结构体定义就在这个头里。
- `SessionStore.h` 不再包含 `game.pb.h`。Login/Reconnect/Validate/CheckOnline/Logout 的请求和响应都是指针或引用，改为 `namespace game` 里的前置声明。`SessionStore.cpp` 自己包含 `game.pb.h`。

#### `*Internal.h` 谁在包含

全库搜索（不含 `.deps`）。只被同模块的实现文件包含：

| 头文件 | 包含者 |
|--------|--------|
| `game/GameLogicInternal.h` | `game/GameLogic*.cpp` |
| `game/MailServiceInternal.h` | `game/MailService*.cpp` |
| `game/GameTcpGatewayInternal.h` | `game/GameTcpGateway*.cpp` |
| `runtime/MapRuntimeInternal.h` | `runtime/MapRuntime*.cpp` |
| `runtime/brpc/GatewayEnterMapInternal.h` | `runtime/brpc/GatewayEnterMap*.cpp` |

没有其他模块的头文件或源文件包含它们。

#### 依赖方向（引号 include，不含 `.deps` / `build`）

扫描约 510 个 `.h/.cpp`。下面是跨目录的包含次数，GameLogic 拆开之后同一组头文件会在多个 cpp 里各计一次。

主要方向：`game` → `runtime`，`game` → `db`，`apps` → `runtime`/`game`，`runtime` → `log`/`base`。

双向：

| 环 | 次数（A→B / B→A） | 这次怎么处理 |
|----|-------------------|--------------|
| `game` ↔ `runtime` | 309 / 74 | 保留。`runtime` 侧主要是 `game.pb.h`、`SessionStore.h`、`PlacementStore.h`、`ProtoFraming.h`、`GameService.h`、`GameLogic.h` |
| `db` ↔ `game` | 4 / 70 | 保留。`db` → `game` 仍是 `MailStore.h`、`MailTypes.h`、`game.pb.h`（`BrpcGameDbRepository.h`）、`SessionStore.h`（`PlayerItemPersistQueue.cpp`） |
| `db` ↔ `runtime` | 16 / 12 | 保留。`IGameDbRepository.h` 和 `gamedb.pb.h` 仍在 `runtime` |
| `tcp` ↔ `runtime` | 5 / 4 | 保留。`TcpConnection.h` 按值持有 `SendBufV2`；`.cpp` 还包含 `AoiStrip.h`、`MoveSendConfig.h`、`NetIoEnvConfig.h`、`ParkProbe.h` |
| `base` ↔ `runtime` | 4 / 42 | 保留。`base/PrometheusMetrics.cpp` 包含 `MapInstanceRegistry.h`、`MapLineView.h`、`OpsMetrics.h`、`ProcessEnvConfig.h` |
| `base` ↔ `log`、`base` ↔ `tcp`、`tcp` ↔ `timer`、`http` ↔ `tcp` | 次数更少 | 保留，只记在这里 |

没有因为这次删 include 形成新的环：`MapRuntime.h` 不包含 `GameLogic.h`，`game.pb.h` 不包含 `SessionStore.h`。没有新文件，CMake 未改。

#### 没改及原因

- 不调整类层次，所以 `runtime` → `game`、`tcp` → `runtime`、`db` → `game`、`IGameDbRepository` 放在 `runtime` 都没动。
- `MailService.h` 仍包含 `game.pb.h`。`std::function<void(game::GameResponse)>` 按值传递响应，不完整类型是否够用拿不准。
- 没把 `GameDbGrantedItem` 抽到更小的头。抽出去才能让 `GameLogic.h` 丢掉整个仓储接口，这次不拆类型。

#### 待确认

- `base/PrometheusMetrics.cpp` 依赖 `runtime`，和 `runtime` → `base` 成环。要把指标实现挪走才会断开，这次不动。
- `TcpConnection` 里的 `SendBufV2` 成员若改成指针，才能去掉头文件里的 `runtime` 包含，但会改对象布局。
- `db` 实现 `IGameDbRepository`，接口仍放在 `runtime`。要倒过来需要改类的所在目录。

#### 检查

- 编译：已有 Debug 构建目录，`cmake --build build --target lunaserver_core -j1` 通过，并编过基线 15 个测试目标。Release 这次没重配。
- 基线：10 个用例 exit 0；五个已知失败的 exit 与去掉时间戳后的 FAIL/OK/PASS 行，和 `docs/archive/refactor_logs/baseline/` 一致。
- `git diff` 检索 `getenv`、`LUNASERVER_`、`lunaserver_.*_total`、`mutex`、`lock_guard`：无匹配行。
- 不是纯搬迁。只改了包含和前置声明，函数体未动。
- 全量 `all` 仍会停在既有的 `gateway_disconnect_async_test` 链接错误，未修。

行数：`GameLogic.h`、`SessionStore.h`、`SessionStore.cpp`。`SessionStore.cpp` 增加一行 `game.pb.h`。

### 方向 6：临时代码（2026-11-30）

先分类。有引用或拿不准的不删。每一类一个提交；没有代码改动的类只记在这里。

#### a) 演示残留

搜索范围：代码、CMake、脚本、Dockerfile、`deploy/`、`.github/`、`docs/`、`README.md`，不含 `.deps`。

删了 `scripts/press_suzhou_1002.sh`。上面这些地方都没有这个文件名。

没删：

| 路径 | 原因 |
|------|------|
| `test/http_server.cpp` | `CMakeLists.txt` 的 `server` 目标；文档也写到它 |
| `static/fileserver.html`、`static/mhw.html` | `AdminHttpRouter` 按 URL 读这两个文件 |
| `static/cat.jpg` | `mhw.html` 引用 |
| `files/a.txt`～`d.txt` | `files/` 是上传目录；`fileserver.html` 注释里有 `a.txt` 示例。删掉会改变目录列表，拿不准 |
| `rocksdb/Demo*`、`proto/kv_demo.proto` | `CMakeLists.txt`、`scripts/gen_proto.sh`、`StartDeps.cpp`、`rocksdb_demo_test` |
| `scripts/refresh_ide.sh`、`scripts/refresh_ide.ps1` | `docs/mmo-migration/00-repository-audit.md` 写了 `scripts/refresh_ide.*` |
| `data/` | 只有 `.gitkeep`，但 `DemoKvStore` 默认写 `data/rocksdb` |
| `tools/` | 不是空目录。`tools/tsan_suppressions.txt` 被 `scripts/test_sanitizers.sh` 使用 |

#### b) 测试专用接口

生产头文件里的 `ForTest` 声明是 31 处、13 个头文件，不是大约 65。65 把测试里的调用也算进去了。

声明收在各类的同一段，并加上 `// 仅供测试使用`。`AoiEvidence.h` 里是一组自由函数，同样收在末尾。函数体、访问级别、数据成员顺序没动。实现仍在原来的 `.cpp`。

#### c) 直接输出

生产代码里直接往终端或文件写的是 9 处，不是大约 19。`snprintf` 没动。`test/` 和 `client/` 没动。

日志宏会加时间、级别和换行，和原来的文本不一致，所以都没改：

- `timer/TimerQueue.cpp`：两处 `printf`，字符串没有换行
- `apps/*_main.cpp`：五处 `fprintf(stderr)`，是启动前的用法提示
- `runtime/BotLoginWave.cpp`：两处 `fprintf` 写的是状态文件和摘要文件，不是日志

#### d) failpoint 与调试命令

没删，判定没改。

- `AllowUnsafeDebugCommandsEnv`：未设置是关。`LUNASERVER_FORMAL` 为真时即使环境变量开着也返回 false。`CommandPolicy.h` 里原来就写了这一点。
- `FailpointDelayMsFromEnv` / `FailpointAbortAfterCommitFromEnv`：未设置分别是 0 和关。函数不读 `LUNASERVER_FORMAL`，变量设上以后 Formal 进程也会延迟或 `_exit(97)`。
- `GameDbAssetStore` 的 `LUNASERVER_FAILPOINT_MUTATION_*`：空或首字符 `0` 则关，也不看 Formal。

演练脚本 `scripts/test_gamedb_unknown_result_failover.sh` 和 `test/gamedb_mutation_atomicity_test.cpp` 仍在使用这些变量。

#### e) 一次性脚本

按文件名整词搜索 `.github/`、`docs/`、`scripts/`（不含脚本自己）。CI、文档、其他脚本都没点名的是：

- `scripts/press_suzhou_1002.sh`（已在 a 删除）
- `scripts/refresh_ide.sh`
- `scripts/refresh_ide.ps1`

`refresh_ide.*` 在审计文档里出现过，所以这两个不删。`scripts/gen_proto.sh` 不在上面三处，但根目录 `README.md` 写了它，也不删。其余脚本至少被其中一处点名。

#### f) 文档

`*_Prompt.md` 四份移到 `docs/archive/`，原文没改。没有 `GameMesh_Cursor_*`。新增 `docs/README.md` 做索引。`docs/release/server-client-foundation-status.md` 里的提示词路径改到 archive。未跟踪的 `docs/LunaServer_Server_Cursor_Foundation_Prompt (1).md` 是重复副本，没有放进仓库。

`LunaServer_Cursor_*.md` 不匹配这两个模式，留在 `docs/`。

#### 检查

- 编译：已有 Debug 构建目录，`cmake --build build --target lunaserver_core -j1` 通过，并编过基线 15 个测试目标。Release 这次没重配。
- 基线：10 个用例 exit 0；五个已知失败的 exit 与去掉时间戳后的 FAIL/OK/PASS 行，和 `docs/archive/refactor_logs/baseline/` 一致。
- `git diff` 检索 `getenv`、`LUNASERVER_`、`lunaserver_.*_total`、`mutex`、`lock_guard` 会碰到这些行，都不是行为改动：
  - `FailpointEnvConfig.h`、`GameDbAssetStore.cpp` 新增的是注释，getenv 调用没改。
  - `press_suzhou_1002.sh` 整文件删除。它自己会设置环境变量，但仓库里没有调用方。
  - 四份提示词原样搬到 `docs/archive/`，正文里的环境变量名字跟着文件走。
- 不是纯搬迁代码。ForTest 只挪了声明；提示词是文件移动。
- 没有新的 CMake 目标，没有新的头文件环。
- 全量 `all` 仍会停在既有的 `gateway_disconnect_async_test` 链接错误，未修。

提交：`55d8153` 删脚本，`9c1904d` 集中 ForTest，`722179e` failpoint 注释，`5c71819` 文档归档。直接输出和一次性脚本清单没有单独提交。

## 第二轮总结

起点 `9a5daba`，收口前最后一笔是 `aa45f6f`。本地 `main` 比 `origin/main` 超前，没有推送。

日志在 `docs/archive/refactor_logs/`。`baseline/` 是方向 0。`final/` 是全部方向做完之后又跑的 15 个用例，去掉时间戳后的 FAIL/OK/PASS 行与基线一致。方向 1–6 当次的完整 stdout 没有另存。没有新的 `/metrics`。CMake 逻辑目标仍是 118 个，名称和顺序与方向 0 相同。

### 各方向

| 方向 | 结果 |
|------|------|
| 0 | 只记录基线。全量 Debug `all` 在 `gateway_disconnect_async_test` 链接失败，未修。`test_unit.sh` 在 `map_runtime_aoi_test` 退出 |
| 1 | 只搬迁：GameLogic、Lua 脚本、进图编排、邮件，以及测试目标进 `test/CMakeLists.txt`。SessionStore / PlacementStore 的方法文件没有再拆 |
| 2 | 按原顺序拆了 Prometheus 三段输出和网关连接/断线回调。事务和状态机没拆 |
| 3 | 判定相同的环境变量改走 `EnvConfig.h`，并写了 `docs/config_flags.md`。更窄的判定仍用原来的 `getenv` |
| 4 | `ParseRequest` 改名；相同的 Trim 和毫秒时钟合并；删了未接入的 `#if 0`。`using namespace std;` 实测是 0 处。`GameLogicForward` 没删 |
| 5 | `GameLogic.h` 去掉 `MapRuntime.h`，`SessionStore.h` 去掉 `game.pb.h`。类层次和已知跨层环没动 |
| 6 | 删了无人引用的 `press_suzhou_1002.sh`；ForTest 声明集中并加注释；failpoint 的默认状态写进注释；四份提示词进 `docs/archive/`。直接输出没有改成日志宏 |

每个方向结束时，指定的 10 个用例 exit 0，五个已知失败的退出码和 FAIL 行与方向 0 一致。收口时 `final/` 再对过一次，仍一致。这里只写「编译通过且测试结果与基线一致」。

### 行数（前 15，排除 `.pb.*`、`.deps`、`build`）

方向 0 当时的前 15，以及现在的行数：

| 方向 0 | 现在 | 文件 |
|--------|------|------|
| 3429 | 305 | `game/GameLogic.cpp`（其余在 Auth/Assets/Map/Social/Internal） |
| 3235 | 3235 | `client/game_tcp_e2e_client.cpp` |
| 3181 | 1471 | `game/PlacementStore.cpp`（另有 `PlacementStoreLua.h` 1724） |
| 2933 | 2362 | `game/SessionStore.cpp`（另有 `SessionStoreLua.h` 582） |
| 1800 | 355 | `game/MailService.cpp`（Query/Claim/Send/Internal 另计） |
| 1560 | 1574 | `runtime/AoiEvidence.cpp` |
| 1474 | 455 | `runtime/brpc/GatewayEnterMapOrchestrator.cpp`（场景在 `GatewayEnterMapScene.cpp` 865） |
| 1246 | 1246 | `db/FriendStore.cpp` |
| 1206 | 1203 | `tcp/TcpConnection.cpp` |
| 1165 | 1165 | `runtime/MapRuntime.cpp` |
| 1094 | 1227 | `game/GameTcpGatewayInternal.cpp` |
| 1056 | 1056 | `test/gamedb_mail_claim_test.cpp` |
| 963 | 963 | `runtime/brpc/GameLogicServiceImpl.cpp` |
| 947 | 941 | `game/FriendService.cpp` |
| 930 | 930 | `runtime/brpc/SessionServiceImpl.cpp` |

现在的前 15 名里，新出现的是 `game/PlacementStoreLua.h`（1724）、`game/GameLogicMap.cpp`（1349）、`db/GameDbAssetStore.cpp`（930）。根 `CMakeLists.txt` 从 1759 行降到 472 行，测试目标在 `test/CMakeLists.txt`（827 行）。

### 还开着的待确认

- `gateway_disconnect_async_test` 链接不到 `SessionStore::Instance` / `MarkDisconnected`。
- `GameLogicForward` 仍注册在 `GameLogicBrpcServer`。
- `test_world_snapshot.sh`、客户端命令 `s2-world-recovery`、枚举 `HttpRequestParaseState`。
- `HttpContext::ParseRequest` 的状态机，以及 `DoClaimMail`、`FriendStore::Apply` / `Accept`、若干仍偏长的 `Handle*` / `AppendPrometheus*` / 测试 `main`。
- SessionStore、PlacementStore 再按方法拆文件。
- 跨层环：`runtime`↔`game`、`tcp` 里的 `SendBufV2`、`IGameDbRepository` 仍在 `runtime`、`base/PrometheusMetrics.cpp` 依赖 `runtime`。
- `MailService.h` 仍包含完整的 `game.pb.h`。`GameDbGrantedItem` 没有抽出去。
- 演示残留：`test/http_server.cpp`、`static/fileserver.html`、`static/mhw.html`、`static/cat.jpg`、`files/a.txt`～`d.txt`、`rocksdb/Demo*`、`proto/kv_demo.proto`、`scripts/refresh_ide.*`。`data/` 和 `tools/` 不是无引用的空目录。
- 生产代码里 9 处 `printf` / `fprintf` 没有换成日志宏。
- `LUNASERVER_FAILPOINT_*` 不读 Formal。未设置时是关；设上以后正式进程也会走到。

### 没有做，也没有验证

- 没有声称行为不变。对照的是现有测试输出。
- 没有修五个已知失败，没有改测试预期，没有为了全绿改 CMake。
- 没有再跑 `./scripts/build.sh Debug` 的全量 `all`，也没有编 Release。
- 方向 1–6 没有把当次 stdout 存成文件。`final/` 是收口时的一次，不是六个方向各自的日志。
- 没有重启 formal 集群，没有再抓 `/metrics`，没有压测。
- 没有把本地提交推到 `origin/main`。

## apps/ 整理（2026-11-30）

阶段 0 到 4 连续做完。检查用的是五个角色二进制，不是全量 `all`。

### 阶段 0

五个目标增量编译 exit 0。当时 formal 集群已用这批二进制在跑，启动日志前 100 行、`/health/ready`、`/metrics` 记在 `docs/archive/refactor_logs/apps_baseline/`。`test_unit.sh` exit 1，停在 `map_runtime_aoi_test`。15 个指定用例里 10 个 exit 0，五个已知失败的退出码与第二轮基线一致。

当时 `apps/` 行数：`ServerBootstrap.cpp` 303，`StartRoles.cpp` 539，`ClusterMonitor.cpp` 509，`AdminHttpRouter.cpp` 505，`PeriodicTasks.cpp` 173，`GmAdmin.cpp` 188，五个 `*_main.cpp` 各约 21–23。

### 阶段 1

`/mhw`、`/mhw.html`、`/fileserver`、`/fileserver.html`、`/download`、`/about` 都在 `AdminHttpRouter.cpp`。`static/index.html` 链到 `/fileserver`。`static/mhw.html` 引用 `cat.jpg`。`GmAdmin.cpp` 的文件列表链到 `/download`。`static/fileserver.html` 注释里有 `/download/a.txt`。CI、deploy、脚本没有这些路由。本阶段不删。

`demo/demo` 与 `asan/asan` 只加了注释：仅调试环境使用，受 `LUNASERVER_ENABLE_ADMIN` / `LUNASERVER_ENABLE_ASAN_CRASH` 控制。`crash_uaf` 全库只有声明、定义和 `AdminHttpRouter.cpp` 一处调用，改名为 `CrashUseAfterFree`。

`WEBSERVER_ENABLE_ROCKSDB` 与 RocksDB demo 没动。

`PeriodicTasks.cpp` 的文件头改成按角色说明周期任务，删掉了“此处补文件级说明”。

### 阶段 2

角色 × 注册表 × 顺序（抽取前后一致）：

| 角色 | 顺序 |
|------|------|
| session | Static（带 `baidu_std`）→ Redis（ready 才注册）→ etcd（enabled 才注册）。只有 Static 成功才打 registered 日志 |
| gamedb | Static → Redis → etcd。不设 protocol |
| gamelogic | Static → Redis → etcd。注册日志在三步之后，不看 Static 是否成功 |
| gateway_push | etcd → Static → Redis。然后 `SetGatewayPushAddr` |
| gateway | Static → Redis → etcd |
| globalservice | Static → etcd。不注册 Redis |

`ReadAddrsWithFallback` 只替换原来的“先 ReadValue，空再读 cnf”。session 的 gamedb 仍读 `config/session.cnf`，gamedb 的 session 仍读 `config/gamelogic.cnf`，globalservice 仍读 `config/globalservice.cnf`。

发现 key：logic 与 session 仍是 `id=addr|id=addr`。gamedb 仍是地址用 `|` 拼起来，没有 `id=`。空发现不覆盖、Session 与静态配置求并集、三个 `static` 上次 key 都留在原来的回调里。

`ClusterMonitor` 拆成清单探活、本地抓取、Prometheus 代理三个 cpp。`ClusterMonitor.h` 的三个公开函数没改。新文件进了 `SRC_BOOTSTRAP`。

五个 `main` 只保留角色名和 usage 字符串，共用 `RunRoleMain`。usage 文案逐字不变。

### 阶段 3

`apps/bootstrap/Role.h`：`ParseRole` / `RoleName` / `HasGameTcp` / `HasBrpcServer` / `IsBackendRole` / `RunsSessionSweep` / `RoleIn`。未知角色的 `RoleName` 是“未知”。启动失败日志仍是 `unknown role=` 加上原来的字符串。`g_process_role` 仍是字符串。

原条件 → 新条件（同一组合在多处复用）：

| 原条件 | 新条件 |
|--------|--------|
| `gamelogic \|\| globalservice \|\| session \|\| gamedb` | `IsBackendRole` |
| `all \|\| gateway` | `HasGameTcp` |
| `gateway \|\| gamelogic \|\| globalservice \|\| session \|\| gamedb`（不含 all） | `HasBrpcServer` |
| `session \|\| all` | `RunsSessionSweep` |
| `session \|\| gateway \|\| all` | `RoleIn(Session, Gateway, All)` |
| `gamelogic \|\| globalservice \|\| gamedb \|\| session \|\| all` | `RoleIn` 这五项 |
| `gamelogic \|\| all` | `RoleIn(Gamelogic, All)` |
| `gamedb \|\| all` | `RoleIn(GameDb, All)` |
| `globalservice \|\| all \|\| gamelogic` | `RoleIn` 这三项 |
| `role == "all"` | `ParseRole == All` |
| `role != "globalservice"` / `!= "gamedb"` | `ParseRole` 不等于对应值 |
| 六个已知角色的或 | `ParseRole != Unknown` |
| 五个 `StartRole*` 分支 | `switch (ParseRole)` |

`test/role_predicate_test.cpp` 对六个角色和未知字符串断言上述判断与旧字符串条件一致。已注册到 `test/CMakeLists.txt`，运行 PASS。

### 阶段 4

做了：SIGTERM 与 SIGINT 共用 `RequestDrainAndQuit`；`asynclog` 改名为 `g_async_log` 并放进匿名命名空间；GM 会话锁放进匿名命名空间；注册 TTL 30、`0.0.0.0:%d`、Gateway claim 的 30 秒、各 `RunEvery` 间隔、`lunaserver_metrics` 提成同值常量；错位的 gamedb/gamelogic/gateway 注释挪到对应函数前；删掉只为了 `(void)` 而拷出来的局部变量。统一签名里仍用到的 `loop` 参数保留 `(void)loop`。

没做，写入待确认：

- `ParseLaunchArgs` 只在“没有第二个端口参数”时把 game_port 设成 http+1。`RunServer` 只要 `game_port <= 0` 且不是 backend 就再设一次。两处不等价，没有合并。
- `BootstrapInstallPeriodicTasks` 没有按角色拆成多个函数。MapLineSync 夹在 Session 块后面，拆开容易把 `RunEvery` 顺序打乱。
- 没有把 `apps/` 的 `#include` 全部重排。改顺序可能碰到宏，这次不动。
- `StartRoles.cpp` 里原来多出来的缩进没有单独做一次 `git diff -w` 为空的提交。

### 检查

五个目标与 `role_predicate_test` 编译通过。正式集群按 `start_formal.sh` 重启后，五个角色都 ready。启动前缀除 gateway 上 GameTcp ready 与 HTTP admin bind 的先后（后台线程和主线程抢日志）外，去掉时间戳、PID、行号后与阶段 0 一致。`/health/ready` 正文一致。`/metrics` 指标名一致。测试集与阶段 0 一致，含五个已知失败。日志和测试输出在 `docs/archive/refactor_logs/apps_stage4/`。

`git diff` 里出现 `RunEvery`、`RegisterInstance`、`signal`、`mutex`：间隔和注册实参没变，信号仍是先 draining 再 Quit，GM 锁只换了作用域。没有新增环境变量名。

### apps/ 整理总结

| 文件 | 整理前 | 整理后 |
|------|--------|--------|
| `ServerBootstrap.cpp` | 303 | 310 |
| `StartRoles.cpp` | 539 | 554 |
| `ClusterMonitor.cpp` | 509 | 88 |
| `ClusterMonitorInventory.cpp` | 0 | 252 |
| `ClusterMonitorScrape.cpp` | 0 | 186 |
| `AdminHttpRouter.cpp` | 505 | 511 |
| `PeriodicTasks.cpp` | 173 | 195 |
| `GmAdmin.cpp` | 188 | 192 |
| `StartDeps.cpp` | 162 | 160 |
| `Role.h` | 0 | 85 |
| 五个 `*_main.cpp` | 约 22 | 13–14 |

待确认：信号处理里 `SetDraining` / `Quit` 是否异步信号安全；globalservice 不注册 Redis 是否有意（这次保持不注册）；`demo/demo` 与 `asan/asan` 是否保留；RocksDB demo 条件编译是否清理；静态页和文件下载是否删除；game_port 两处默认值是否以后收成一处；周期任务是否再按角色拆函数；include 顺序是否统一。

没有做：没有压测，没有故障演练，没有跑集群级端到端。没有修 `gateway_disconnect_async_test`。没有编 Release。阶段 1–3 没有各自存一份重启日志，阶段 4 的对照覆盖的是这些改动合在一起之后的进程。只能写：编译通过，且启动日志、测试结果与基线一致。

## apps/ 收尾

### 做了什么

| 事 | commit | 结果 |
|----|--------|------|
| StartRoles 函数体左移一层缩进 | `c5d7155` | 只改空白。309 行缩进变了，行数仍是 554 |
| 去掉三处 `(void)loop;` | `82c7992` | Session / GameDB / GameLogic 的函数体里没有用 `loop`。签名仍是 `EventLoop *` 加 `RoleStartOpts`，形参改成 `EventLoop * /*loop*/` |
| `Start(listen, 30)` 命名 | `ce6ee9e` | 三处都是 brpc `idle_timeout_sec`，新增 `kBrpcIdleTimeoutSec = 30`，没有拿 `kRegistryTtlSec` 去替换 |
| 周期任务顺序注释 | `424d8a4` | 只加注释，函数没拆 |
| 补证据 | 本节同一次提交 | `role_predicate_test` 退出码 0。此前只在文字里写了 PASS，这次把输出存进 `docs/archive/refactor_logs/apps_finish/` |

`StartRoles.cpp` 收尾前 554 行，收尾后 552 行：删了 3 行 `(void)loop;`，加了 1 行 `kBrpcIdleTimeoutSec`。

`git show -w --stat c5d7155`：

```
 apps/bootstrap/StartRoles.cpp | 0
 1 file changed, 0 insertions(+), 0 deletions(-)
```

`git diff -w --numstat c5d7155^ c5d7155` 是 `0 0`。

五个目标重新编译通过，日志在 `docs/archive/refactor_logs/apps_finish/build.log`。集群重启后，session、gamelogic、globalservice、gamedb 的启动前缀与 `apps_baseline` 一致。gateway 这次没有换序。gamedb 有一行 brpc `iobuf_profiler` 前面的数字每次启动都变，`sample_rate=100` 没变，写在 `log_diff.txt`。`/health/ready` 一致，`/metrics` 指标名一致。测试集与基线一致，五个已知失败的退出码和 FAIL/OK/PASS 行一致。

编译通过且启动日志、测试结果与基线一致。

### 静态页和文件下载（只列清单，不删）

先前只有一段摘要，这里按文件补全。搜索不含 `.deps`。scripts、`docs/`、`.github/`、`deploy/` 没有这些路由。CI 里的 `actions/download-artifact` 不是本服务的 `/download`。

| 路由 | 引用 |
|------|------|
| `/mhw`、`/mhw.html` | `apps/bootstrap/AdminHttpRouter.cpp` 读取 `static/mhw.html`。`static/mhw.html` 引用 `cat.jpg` |
| `/fileserver`、`/fileserver.html` | `AdminHttpRouter.cpp` 读取 `static/fileserver.html`，文件空则 `BuildFileHtml()`。`static/index.html` 有链接。缺省首页 HTML 里也有 `/fileserver` |
| `/download` | `AdminHttpRouter.cpp` 调 `DownloadFile`。`GmAdmin.cpp` 的文件列表写成 `/download?file=`。`static/fileserver.html` 注释里有 `/download/a.txt` |
| `/about` | 只在 `AdminHttpRouter.cpp`，返回一段固定 HTML |
| files 列表 | `AdminHttpRouter.cpp` 的 `/api/files` 调 `BuildFilesJson()`。声明在 `GmAdmin.h` |

### 仍开着的待确认

- 信号处理函数里调用 `SetDraining` / `EventLoop::Quit` 是否异步信号安全。
- globalservice 不注册 Redis 是否有意。这次仍不注册。
- `demo/demo` 与 `asan/asan` 固定口令是否保留。
- `WEBSERVER_ENABLE_ROCKSDB` 和 RocksDB demo 是否清理。
- 上面这些静态页和文件下载路由是否可以删。
- `BootstrapInstallPeriodicTasks` 不拆。`MapLineSync::Install()` 在 Session 块之后、Placement 自动恢复之前，拆开容易打乱 `RunEvery` 顺序。
- `#include` 顺序没有统一。
- `ParseLaunchArgs` 与 `RunServer` 两处 game_port 默认值不等价，没有合并。
- `StartDeps.cpp` 在未启用 ROCKSDB 的 `#else` 里有 `(void)role;`，没有动。

### 没有做，也没有验证

没有压测，没有故障演练，没有集群级端到端。没有编 Release。没有修 `gateway_disconnect_async_test`。

## 整库收尾：阶段 0 基线

基线提交是 `b635c81`。这一节只记录扫描和编译结果，没有改业务代码。

扫描（移动文档之前）：`docs/` 12M，顶层文件 62 个；`scripts/` 文件 90 个。格式化范围内（`apps/` `base/` `db/` `game/` `http/` `log/` `redis/` `runtime/` `tcp/` `timer/`，排除 `*.pb.h`、`*.pb.cc`、`*Lua.h`）382 个文件，超过 140 列的行 36 行。

五个目标增量编译退出码 0。`test/` 里 `lunaserver_add_test` 106 个目标逐个 `-j1` 编译，9 个失败，其余通过。失败名单写在 `docs/archive/refactor_logs/final2_baseline/build_tests.exit`：

| 目标 | 现象 |
|------|------|
| `gateway_disconnect_async_test` | 链接缺 `SessionStore::Instance` / `MarkDisconnected` |
| `gateway_conn_race_test` | 链接缺 `RedisPool` / `RedisClient::Eval` |
| `player_transfer_test` | `game::LoginReq` 等类型不完整 |
| `aoi_move_rotate_test`、`aoi_park_rotation_test` | 链接缺 `AoiNoteMoveSilenceMs` |
| `service_health_test` | 找不到 `AuthServiceImpl.h` |
| `detach_join_test` | 找不到 `SessionStore.h` |
| `rocksdb_demo_test` | 当前构建没有这个目标（`No rule to make target`） |
| `reactor_integration_test` | 找不到 `game.pb.h` |

这些失败按原样保留，没有修。具体报错在 `build_tests_errors.log`。

`scripts/test_unit.sh` 退出码 1，停在 `map_runtime_aoi_test`。另外 10 个常规用例退出码 0：`aoi_present_slice_test`、`aoi_leave_slot_test`、`aoi_extrapolate_tick_test`、`reconnect_transaction_test`、`login_admission_test`、`placement_store_test`、`message_route_test`、`map_line_test`、`phase1_gateway_boundary_test`、`gateway_logout_policy_test`。五个已知失败退出码都是 1：`map_runtime_aoi_test`、`leave_pending_audit_test`、`aoi200_subscription_test`、`auth_session_boundary_test`、`phase2_transfer_snapshot_test`。FAIL 行摘在 `known_fail_lines.txt`。输出都在 `docs/archive/refactor_logs/final2_baseline/`。

## 整库收尾：阶段 A 文档

提交 `fc579f9`：用 `git mv` 把 12 个历史提示词移到 `docs/archive/`（11 个 `LunaServer_Cursor_*.md`，加上 `LunaServer_最新稳定版本评估_f95fe7f.md`）。正文没有改。未跟踪的 `docs/LunaServer_Server_Cursor_Foundation_Prompt (1).md` 和那份 docx 没有加进仓库。

引用已改到新路径的文件：`AGENTS.md`、根目录 `README.md`、`docs/mmo-migration/` 下五份状态、三份 stable minimum、三份 stable remediation、三份 urgent audit、`urgent_minimum_stable_fix_phase1_progress.md`、`distributed_remediation_progress.md`、`three_phase_remediation_steps.md`、`stable_server_wp1_progress.md`，以及 `docs/perf_audit/` 里 8 份验收记录。`REFACTOR_NOTES.md` 里已经写过的旧路径没有回改。

压测与诊断导出（只移动，不删除）。移动前都在 `docs/` 下，移动后在 `docs/archive/data/` 下。体积是移动后 `du -sh`：

| 目录 | 体积 | 引用 |
|------|------|------|
| `client-movement-20261113-224103` | 3.4M | `docs/perf_audit/egress_enforce_acceptance_20261113.md` |
| `client-movement-20261113-231200` | 184K | 同上 |
| `export-20261114-231805` | 408K | `p0_egress_enforce_acceptance_20261114.md` |
| `export-20261114-235221` | 104K | `p1_extrapolate_acceptance_200_20261114.md` |
| `export-20261115-000623` | 408K | `p1_extrapolate_acceptance_905_20261115.md` |
| `export-20261115-002756` | 408K | `p1b_extrapolate_acceptance_905_20261115.md` |
| `export-20261115-100522` | 412K | `p1c_extrapolate_acceptance_905_20261115.md` |
| `export-20261116-001414` | 816K | `p1f_extrapolate_acceptance_905_20261116.md`。目录里还嵌着一份 `export-20261117-000141` |
| `export-20261117-000141` | 408K | `p1g_extrapolate_acceptance_905_20261117.md` |
| `loadtest600` | 40K | 在 `*.md` / `*.sh` / `*.yml` 里没有引用 |
| `loadtest605` | 32K | 同上 |
| `loadtest605_v2` | 32K | 同上 |

未跟踪的 `docs/client-movement-20261113-230053/` 留在原处，没有 `git add`。

`docs/README.md` 改成按主题分类的索引：架构与设计、AOI、登录与会话、邮件与好友、压测与验收、运维、归档。原文档正文没有改写。

Markdown `]( )` 链接：移动前 0，移动后 0。反引号里的 `docs/` 路径：移动前 141 处，其中 5 处是通配或占位（`PHASE*_STATUS.md`、`loadtest*`、`mmo-migration/*`、`runbook/*`、`baselines/YYYYMMDD-HHMMSS-metrics.txt`），不是断掉的具体文件。移动后 155 处，对不上文件系统的仍是那 4 个通配或占位（`loadtest*` 已从索引里拿掉）。具体文件路径没有新增失效。

本阶段 `git diff 4616e4a..fc579f9 --stat` 是 177 个文件，31886 行增、31872 行删，都是整文件搬家加路径替换。`git diff -w --stat` 数字一样。没有 `.cpp` / `.h`。

五个目标编译退出码都是 0。106 个测试目标里失败的仍是基线那 9 个。`test_unit.sh` 退出码 1。十个常规用例退出码 0，五个已知失败退出码 1，FAIL/OK/PASS 行与基线一致。输出在 `docs/archive/refactor_logs/final2_stageA/`。

编译通过且测试结果与基线一致。

## 整库收尾：阶段 B 脚本索引

提交 `6f62673` 只新增 `scripts/README.md`。90 个原有文件都写进了索引。没有改脚本内容、文件名或可执行位。

没有任何引用（CMake、其他脚本、`.github/workflows`、`docs/`、根目录 `README.md`、`AGENTS.md`、`deploy/`、`Dockerfile`，不含脚本自己）的是：

| 文件 | 文件头写的用途 |
|------|----------------|
| `run_local.sh` | `exec start_formal.sh` |
| `test_gateway_active_reconnect.sh` | 同一活动 Session 在杀掉 gw0 后从 gw1 Reconnect |
| `loadtest_summary.py` | 按时间窗汇总 Prometheus，缺指标打印「缺失」 |

`refresh_ide.sh` / `refresh_ide.ps1` 只在本文历史段落里被点名。`aoi_reconcile.py` 被 `docs/perf_audit/stalled_conn_investigation.md` 引用；`run/formal/` 里还有一份未跟踪笔记提到它。

成对脚本的区别写在 `scripts/README.md` 末节，是读正文得到的，不是按文件名猜的。`run_version.sh` 只打印版本，不启动进程。`start_cluster.sh` 和 `run_local.sh` 都转去 `start_formal.sh`，前者会先设 formal 的绑定和 admin 默认值。

Dockerfile 和 compose 只对比，不合并：

- 根目录 `Dockerfile` 是多阶段：CentOS 8 里编译，再把 `build/test` 下五个二进制和 `deploy/docker-entrypoint.sh` 拷进运行层，并用 yum 装 openssl、mysql-libs、hiredis、protobuf、gflags、leveldb、zlib、curl。
- `deploy/Dockerfile.runtime` 不编译。它拷贝调用方已经准备好的 `lib/`、五个二进制和同目录的 `docker-entrypoint.sh`，yum 只装 openssl、zlib、curl、ca-certificates，并写 `ldconfig` 和 `LD_LIBRARY_PATH`。
- 根目录 `compose.yml` 只有三行，`include` 指向 `deploy/compose.cluster.yml`。
- `deploy/compose.cluster.yml` 用宿主机网络挂载 `build/test` 里的二进制，拉起 session、gamedb、logic、gateway、globalservice；MySQL 和 Redis 在 `deps` profile 里。
- `deploy/compose.dev.yml` 只有 etcd 和 NATS，没有游戏进程。

演示残留本轮不删。引用情况：

| 路径 | 引用 |
|------|------|
| `files/a.txt`～`d.txt` | `static/fileserver.html` 注释里的示例；上传目录列表会看到它们 |
| `static/mhw.html` | `AdminHttpRouter` 的 `/mhw`；页面里引用 `cat.jpg` |
| `rocksdb/Demo*` | `CMakeLists.txt`、`StartDeps.cpp`、`test/rocksdb_demo_test.cpp` |
| `data/` | 只有 `.gitkeep`；`DemoKvStore` 默认写 `data/rocksdb` |
| `tools/` | 不是空目录。`tools/tsan_suppressions.txt` 被 `scripts/test_sanitizers.sh` 使用 |

`git diff d5aa0dc..6f62673 --stat` 只有 `scripts/README.md`，172 行。没有 `.cpp` / `.h`。

五个目标编译通过。测试目标失败名单与基线相同。`test_unit.sh` 退出码 1。十个常规用例和五个已知失败的退出码、FAIL/OK/PASS 行与基线一致。输出在 `docs/archive/refactor_logs/final2_stageB/`。

编译通过且测试结果与基线一致。

## 整库收尾：阶段 C 格式

配置提交：

| 提交 | 内容 |
|------|------|
| `7350646` | `.clang-format`。4 空格、花括号跟在行尾、指针和引用靠右、列宽 100。不排序 include，不断开字符串 |
| `bf57b87` | `SortUsingDeclarations: false`。试跑时 clang-format 12 会按字母重排 `using`，那是 token 顺序，已关掉 |
| `5264f6d` | 纯格式化，无语义变更。224 个手写源文件 |
| `0242f08` | `.git-blame-ignore-revs` 写入 `5264f6d5c0107199bd49548404051b334e6d72a0`。`docs/README.md` 写了 `git config blame.ignoreRevsFile .git-blame-ignore-revs`。没有改本机 git config |
| `4bcab37` | `.clang-tidy`。只开四项，没有加进 CI |

格式化范围是 `apps/` `base/` `db/` `game/` `http/` `log/` `redis/` `runtime/` `tcp/` `timer/`，382 个文件里 224 个有空白差异。排除了 `*.pb.h`、`*.pb.cc`、`*Lua.h`、`test/`、`client/`。用的是 clang-format 12.0.0（本机 yum 只有 clang-format 7，7 会把长字符串拆开）。

`git diff --stat bf57b87 5264f6d`：224 files，3178 insertions，3313 deletions。`git diff -w --shortstat`：1783 insertions，1918 deletions。`-w` 仍会显示换行位置变化。把每个文件去掉全部空白后再比，382 个文件都相同。`OpsMetrics.cpp` 和 `AoiEvidence*.cpp` 的字符串字面量逐条相同。

超过 140 列的行：格式化前 36，格式化后 31。剩下的是没被拆开的长字符串。

五个目标编译通过。测试目标失败名单与基线相同。`test_unit.sh` 退出码 1。十个常规用例和五个已知失败的退出码、FAIL/OK/PASS 行与基线一致。

`/metrics`：格式化前抓了一次，重新编译并 `start_formal.sh` 之后再抓一次。两边都出现的 `# HELP` / `# TYPE` 文本一致。gateway 重启后少了 `lunaserver_gateway_onmessage_*`、`lunaserver_gateway_batch_frames_*`（gw1 还有 `lunaserver_error_code_total`）。这些名字仍在 `OpsMetrics.cpp` 里，重启后还没有连接打过这些计数，所以这次没打出来。其它角色 247 或 248 个名字完全一致。

clang-tidy 7.0.1 对范围内 170 个 `.cpp` 跑了一遍。原始告警 46 条，按文件和行去重后 9 处：`performance-unnecessary-value-param` 8 处，`bugprone-use-after-move` 1 处（`MapRuntimePresent.cpp:227` 的 `batch`）。另外 4 个翻译单元解析时报了编译错误，没有算进这 9 处。这一轮不改这些告警。

编译通过且测试结果与基线一致。

## 整库收尾：阶段 D ctest

提交 `b49e7fd`。根 `CMakeLists.txt` 原来就有 `enable_testing()`，`lunaserver_add_test` 只 `add_executable`，`add_test` 在根列表里对名字以 `_test` 结尾的可执行文件注册。`ctest -N` 列出 96 个。`scripts/test_unit.sh` 直接跑 50 个二进制，另外还做协议导出的 hash 对比、manifest 字段检查和 `check_luna_protocol_contract.sh`。这三步没有放进 ctest。多出来的 ctest 项是脚本没点名的 `*_test`。

标签：`unit` 67 个（含五个 `known_failure`），`integration` 29 个，`aoi` 12 个（同时带 `unit`），`known_failure` 5 个。`redis_pool_acquire_test` 用假客户端，不连 Redis，留在 `unit`。`reactor_integration_test` 是进程内 socketpair，不连外部服务，也留在 `unit`，名字像集成测试，待确认。`leave_pending_audit_test` 只标了 `unit` 和 `known_failure`，没有标 `aoi`，待确认。`formal_mysql_boundary_test` 只检查禁止建池，不连 MySQL，留在 `unit`。

`protocol_compat_test` 由 `cmake/run_protocol_compat_ctest.sh` 先导出 descriptor，再把已发布的 `game.desc` 和这份导出传给二进制。`ctest -LE known_failure` 里它 Passed。`test_unit.sh` 没改。

直接跑二进制：十个常规用例退出码 0，五个已知失败退出码 1，FAIL/OK/PASS 行与基线一致。`test_unit.sh` 退出码 1。`ctest -L known_failure` 五个都失败，日志里的 FAIL 行都能在基线里找到；ctest 自己的退出码是 8（5 个失败），不是单个二进制的 1。

`ctest -LE known_failure` 退出码 8，91 个里 8 个没过，不是全绿：

| 用例 | ctest 结果 |
|------|------------|
| `aoi_client_model_test` | Failed，`FAIL aoi_client_model_test unified seed=7` |
| `world_snapshot_test` | 打印了 `OK world_snapshot_test` 之后 `terminate called without an active exception` |
| `gateway_disconnect_async_test`、`gateway_conn_race_test`、`aoi_move_rotate_test`、`aoi_park_rotation_test`、`reactor_integration_test` | Not Run，没有可执行文件（和基线链接失败同一批） |
| `mail_claim_integration_test` | Failed，两处断言 `db_after == 1` / `CountMailAssetRows(mail2) == 1` |

`player_transfer_test`、`service_health_test`、`detach_join_test` 这次链接仍然失败，但 `build/test/` 里留着旧二进制，ctest 跑了旧文件并显示 Passed。不能把这当成这次链接成功。

五个目标编译通过。测试目标失败名单与基线相同。没有改 `.github/workflows`。

CI 若要改用 ctest，建议是：单元用 `ctest -L unit -LE known_failure`，集成在 Redis 和 MySQL 就绪后用 `ctest -L integration`。不要删 `known_failure`。链接失败、没有二进制的目标会让 `ctest -LE known_failure` 非零，要先决定是修链接还是在 CI 里单独排除，那一步本轮不做。现有 `test.sh` / `test_unit.sh` 可以继续用。

编译通过且测试结果与基线一致。`ctest -LE known_failure` 不是全绿，失败名单如上。

## 整库收尾整理

| 阶段 | 提交 | 结果 |
|------|------|------|
| 0 基线 | `4616e4a` | 五个目标通过。`test_unit.sh` 退出码 1。十个常规用例通过，五个已知失败退出码 1 |
| A 移动 | `fc579f9` | 12 个提示词到 `docs/archive/`，12 个导出目录到 `docs/archive/data/` |
| A 说明 | `d5aa0dc` | 索引和链接检查 |
| B 索引 | `6f62673` | 只新增 `scripts/README.md` |
| B 说明 | `12829e6` | 引用清单、Docker/compose 差异 |
| C 配置 | `7350646`、`bf57b87` | `.clang-format` |
| C 格式化 | `5264f6d` | 纯格式化，无语义变更 |
| C blame | `0242f08` | `.git-blame-ignore-revs` |
| C tidy | `4bcab37` | 只提交配置 |
| C 说明 | `238ce69` | 指标和告警数量 |
| D ctest | `b49e7fd` | 标签和 `docs/testing.md` |

`docs/` 整理前 12M、顶层文件 62 个。整理后顶层文件 51 个（12 个提示词移进 `docs/archive/`，新增 `docs/testing.md`）。体积变成 14M，多出来的是 `docs/archive/refactor_logs/final2_*`。`scripts/` 从 90 个文件到 91 个，多了 `scripts/README.md`。超过 140 列的行从 36 行降到 31 行，剩下的是没拆开的长字符串。

ctest：96 个用例。`unit` 67，`aoi` 12，`integration` 29，`known_failure` 5。说明在 `docs/testing.md`。

待确认，本轮没改：

- 全局单例的依赖图和线程安全。提示里写约 62 个 `Instance()`、约 1373 次调用。这次用 `::Instance(` 搜索到大约 2404 处、分布在 179 个文件，定义形态 `&Instance()` 至少出现在 129 个文件。口径和提示不一致，没有画依赖图。
- 提示里的 117 个没有 namespace 的头文件。本轮没有重数，也没有改。
- 统一错误类型（bool + err 字符串和 `LOG_ERROR` 混用）。
- `Dockerfile` 与 `deploy/Dockerfile.runtime`、`compose.yml` 与 `deploy/compose.*.yml` 的差异写在阶段 B，没有合并。
- `scripts/aoi_reconcile.py` 被 `docs/perf_audit/stalled_conn_investigation.md` 引用。
- 演示残留 `files/a.txt`～`d.txt`、`static/mhw.html`、`rocksdb/Demo*`、`data/`、`tools/` 没删，引用写在阶段 B。
- `leave_pending_audit_test` 要不要标 `aoi`。
- `reactor_integration_test` 要不要改标 `integration`。它不连外部服务，但当前也链接失败。
- `redis_pool_acquire_test` 用假客户端，标了 `unit`。
- `test_unit.sh` 里的两次导出 hash 和 manifest 检查没有搬进 ctest。
- clang-tidy 的 9 处告警，以及 4 个没解析完的翻译单元。

没有做，也没有验证：没有压测，没有集群级端到端，没有编 Release，没有改 CI，没有修五个已知失败用例，没有做单例、命名空间或错误类型的结构性重构。

阶段 D 的 `git diff` 只有 `CMakeLists.txt`、`cmake/run_protocol_compat_ctest.sh`、`docs/README.md`、`docs/testing.md`。格式化那一次之外，没有 `.cpp` / `.h` 的 token 改动。

编译通过且测试结果与基线一致。

## 验证补充

只跑命令和记结果。没有改业务代码、测试预期、CMake 目标名，也没有修失败用例。输出在 `docs/archive/refactor_logs/final2_verify/`。本机 git 是 1.8.3.1，没有 `git worktree`，整理前的树用 `git clone --shared` 放到 `/root/project/luna-pre-4616e4a` 再检出 `4616e4a`，没有动当前工作区的检出。磁盘当时只剩约 3.5G，把 `log/*.log` 里的运行日志截成空文件（没有动 `log/*.cpp`、`log/*.h`），用来放下第二次构建。验证结束后删掉了临时克隆和 `build-verify/`。

依赖状态：Redis `127.0.0.1:6379`，密码来自 `config/redis.cnf`，`redis-cli ping` 为 `PONG`。MySQL `127.0.0.1:3306`，库 `metrics`，`SELECT 1` 退出码 0。`mail_claim_integration_test` 和 `world_snapshot_test` 都走这份 `mysql.cnf`。克隆出来的树没有未入库的 `config/*.cnf`，跑整理前的这两个用例前，把当前仓库的 `config/*.cnf` 拷进了克隆的 `config/`。

### 验证 1：三个用例整理前是否已经失败

整理前提交 `4616e4a`。当前二进制是 `build/test/` 里带 `b49e7fd` 的那一版。`world_snapshot_test` 的 shell 退出码两边都是 134（SIGABRT）。

| 用例 | 整理前退出码 | 整理前 FAIL 行 | 当前退出码 | 当前 FAIL 行 | 结论 |
|------|--------------|----------------|------------|--------------|------|
| `aoi_client_model_test` | 1 | `FAIL seed=7 no LEAVE for entity 2`；`FAIL aoi_client_model_test unified seed=7` | 1 | 同样两行 | 原本就失败 |
| `mail_claim_integration_test` | 1 | `db_after == 1`；`bag_after == bag_before + 3`；`CountMailAssetRows(mail2) == 1`；`3 assertion(s) failed` | 1 | 同样三处断言 | 原本就失败 |
| `world_snapshot_test` | 134 | 无 `FAIL` 行。先打印 `terminate called without an active exception`，最后一行是 `OK world_snapshot_test aoi=1 baseline=42` | 134 | 同样 | 原本就失败 |

没有「整理后新增失败」，没有做 bisect。

### 验证 2：干净目录重新构建后的 ctest

`LUNASERVER_BUILD_DIR=build-verify`、`LUNASERVER_JOBS=1`、`./scripts/build.sh Debug`。这次 `all` 在 `gateway_conn_race_test` 链接失败处停住，退出码 2。接着在同一目录执行 `gmake -k -j1`，把后面的目标继续编完。日志是 `build_verify.log` 和 `build_verify_keep.log`。

五个角色目标在停住之前已经 `Built`：`server`、`globalservice`、`gateway`、`session`、`gamelogic`、`gamedb`。

没有编出可执行文件的测试目标：

| 目标 | 原因 |
|------|------|
| `player_transfer_test` | 编译失败：`game::LoginReq` 等类型不完整 |
| `service_health_test` | 编译失败：`AuthServiceImpl.h` 找不到 |
| `detach_join_test` | 编译失败：`SessionStore.h` 找不到 |
| `reactor_integration_test` | 编译失败：`game.pb.h`、`ProtoFraming.h` 找不到 |
| `gateway_disconnect_async_test` | 链接失败：`SessionStore::Instance` / `MarkDisconnected` |
| `gateway_conn_race_test` | 链接失败：`RedisPool` / `RedisClient::Eval` |
| `aoi_move_rotate_test`、`aoi_park_rotation_test` | 链接失败：`AoiNoteMoveSilenceMs` |

`rocksdb_demo_test` 不在这 96 个 ctest 里（`ENABLE_ROCKSDB=OFF`）。

`ctest -N`：96。标签 `unit` 67、`aoi` 12、`integration` 29、`known_failure` 5。

`ctest -L known_failure` 退出码 8，5 个都失败。`ctest -LE known_failure` 退出码 8，91 个里 11 个没过。

未通过用例的分类：

| 分类 | 用例 |
|------|------|
| 无可执行文件（编译失败） | `player_transfer_test`、`service_health_test`、`detach_join_test`、`reactor_integration_test` |
| 无可执行文件（链接失败） | `gateway_disconnect_async_test`、`gateway_conn_race_test`、`aoi_move_rotate_test`、`aoi_park_rotation_test` |
| 断言失败 | `aoi_client_model_test`、`mail_claim_integration_test`，以及五个 `known_failure` |
| 崩溃 | `world_snapshot_test`（打印 OK 之后 SIGABRT，ctest 记为 `OTHER_FAULT`） |

和上一轮 `docs/archive/refactor_logs/final2_stageD/` 的 ctest 对照：96 个用例里只有 3 个状态变了。

| 用例 | 上一轮（旧 `build/test`） | 这次干净构建 | 原因 |
|------|---------------------------|--------------|------|
| `player_transfer_test` | Passed | Not Run | 干净构建没有这个可执行文件。上一轮 Passed 来自目录里留下的旧二进制 |
| `service_health_test` | Passed | Not Run | 同上 |
| `detach_join_test` | Passed | Not Run | 同上 |

其余 93 个状态没变，包括三个原本就失败的用例，以及五个 `known_failure`。

### 验证 3：有流量时的 /metrics 指标名

两边都用当前仓库的 `build/test/game_tcp_smoke_client 127.0.0.1 8081 register verify-metrics-1`。客户端退出码都是 12，输出都是 `register fail ok=0 msg=device_id and password(>=6) required`（hello 已经发出，注册因为这个客户端没带密码而失败）。

整理前：检出 `4616e4a` 的五个角色二进制（嵌入的 git sha 是 `4616e4a376c5544341a0ea21bae97e8fb822cce7`），用那份树的 `start_formal.sh` 起来，抓 `127.0.0.1:8080/metrics`。当前：`build/test` 里嵌入 sha `b49e7fd` 的正式集群，同样抓一次。

去掉数值后，gateway 指标名都是 261 个，只在一边出现的名字是 0。`lunaserver_gateway_onmessage_total`、`lunaserver_gateway_onmessage_us_total`、`lunaserver_gateway_onmessage_us_p50`、`lunaserver_gateway_onmessage_us_p95`、`lunaserver_gateway_onmessage_us_p99`，以及 `lunaserver_gateway_batch_frames_total`、`lunaserver_gateway_batch_frames_p50`、`lunaserver_gateway_batch_frames_p95`、`lunaserver_gateway_batch_frames_p99`，两边都有。上一轮重启后这几项没打出来，是当时还没有这批 TCP 请求。

### 结论

十五个指定用例与基线一致。其余失败用例的整理前状态为：`aoi_client_model_test`、`mail_claim_integration_test`、`world_snapshot_test` 在 `4616e4a` 就已经失败，退出码和 FAIL 行与当前一致；`player_transfer_test`、`service_health_test`、`detach_join_test` 在干净构建下编译失败，上一轮 ctest Passed 来自旧二进制；`gateway_disconnect_async_test`、`gateway_conn_race_test`、`aoi_move_rotate_test`、`aoi_park_rotation_test`、`reactor_integration_test` 仍然没有可执行文件。

仍未验证：压测、集群级端到端、Release 构建、CI 改用 ctest。

## 解冻后优化

按评估后的范围做。阶段 0a、0b 不重跑，沿用上面的「验证补充」。允许改行为的只有信号退出这一条。固定口令和命令表启动失败只写了方案，没有改默认行为。

### 阶段 0

五个已知失败的定性（读测试和实现，不修）：

| 用例 | 结论 | 证据 |
|------|------|------|
| `map_runtime_aoi_test` | 代码缺陷 | 只失败 `AOI position walks toward the destination`。测试在最多 8 秒里收集 op==2 的 `snapshot.x`，要求落在 (14, 35)。`EmitTo` 把 `snapshot.x` 设成 `aoi_x`。同一次日志里 LEAVE 的断言没有失败，说明离开事件已经出现，中间 MOVE 坐标没有进这个区间。`ERR_STALE_SEQ` 是后面的 seq 检查打的，不是这条断言 |
| `leave_pending_audit_test` | 测试预期过时 | `FailLeaves` 要 op==3 且 `notify_version != 0`。长步现在只要 ≥0.4 米就滑行（`MapRuntimeMove.cpp` 注释写以前 8 米才走）。测试把时钟冻在同一个毫秒，第一拍 `AdvancePresented` 没有时间差，发不出 LEAVE，于是整串 pending 断言一起失败 |
| `aoi200_subscription_test` | 测试预期过时 | 只有 `AOI200-06 events converge to snapshot` 失败。`Move` 即使 `ignore_speed` 也走滑行，函数返回时呈现格子还在远处，测试没有再调用 `AdvancePresented` |
| `auth_session_boundary_test` | 测试预期过时 | `SendBySession` 的返回类型是 `int`，找不到会话时返回 -1。测试写成 `!SendBySession(...)`。-1 在布尔上下文里是真，所以「拒绝」被判失败。`FindBySession("sess-old")` 那条是过的 |
| `phase2_transfer_snapshot_test` | 测试预期过时 | 只导入背包，没有进图。`BuildFullStateSnapshot` 在 `not_on_map` 时故意 `set_ok(false)` 并返回 false，注释写明不能用 ok=true 加空视野把客户端周围的人清掉。日志是 `full snapshot not on owner` |

`LUNASERVER_COVERAGE` 已加到根 `CMakeLists.txt`，默认关闭，不能和 ASan/TSan/UBSan 一起开。没有跑 gcov：现有 `build/` 约 5.6G，再做一份插桩构建会把磁盘打满。

表征测试：`aoi_present_batch_reuse_test` 锁住 `AoiPushBatch` 被 move 之后 `events` 为空、`enqueued_ms` 仍是 0。`event_loop_signal_quit_test` 对循环线程发 `SIGUSR1`，退出 0 毫秒量级，hook 调用 1 次。`metrics_name_snapshot_test` 只比 `127.0.0.1:8080/metrics` 的名字和 `test/data/gateway_metric_names.txt`（261 个，来自上一轮有流量的抓取）。刚重启、还没有 TCP 请求时少 12 个名字，包括 `lunaserver_gateway_onmessage_*` 和 `lunaserver_gateway_batch_frames_*`。用同一条 `game_tcp_smoke_client ... register verify-metrics-1` 打过之后，测试退出码 0，261 个名字对齐。

SessionStore、PlacementStore、DoClaimMail、FriendStore 的表征测试没有补。没有这些测试，就不拆这些类。

### 阶段 1

`AdvancePresented` 在 `push_back(std::move(batch))` 之后改成 `batch = AoiPushBatch{}; batch.map_instance_id = item.first`。`MapRuntime*.cpp` 没有给 `enqueued_ms` 赋值，表征测试锁住 move 后它仍是 0。

信号（这一条改了行为）：`RequestDrainAndQuit` 不再在信号处理函数里调用 `SetDraining`。它只调用 `EventLoop::NotifyQuitFromSignal`（写 eventfd，置 `sig_atomic_t`）。循环线程醒来后先跑 `SetBeforeQuitHook`，里面才 `SetDraining(true)`，然后退出。`Quit()` 在循环线程里本来就不写 eventfd，所以信号打在循环线程上时不再干等 `Poll(1000)`。`epoll wait error: Interrupted system call` 仍会出现在信号打断 `epoll_wait` 的时候，测试退出码是 0。

所有权：`AsyncLogging` 改由 `unique_ptr` 持有，停的时候仍是先 `Stop()` 再释放。`GameTcpGateway` 改由 `unique_ptr` 持有，停的时候仍是先 `RequestQuit()` 再 `reset()`。`g_main_loop` 保持原始指针。

生产代码里 `\bnew\s+` 这次扫到 37 处（排除 test、pb、Lua 头）。没有把这 37 处全部改掉。其余的没有单独的生命周期测试，留在待确认。

文件作用域 `g_*` 定义远多于提示里的约 7 个（扫描里光能对上「类型 + g_名字」的就有一百多行，大量在 `AoiEvidence.cpp` 的匿名命名空间）。没有把它们收进一个启动对象。

遗留清单，不删：

| 项 | 引用 | 建议 |
|----|------|------|
| `GameLogicForward` | `GameLogicBrpcServer.cpp` 仍注册；`BrpcTransport.cpp` 写正式路径走 `Dispatch` | 待确认，不在这个阶段删 |
| `WEBSERVER_ENABLE_ROCKSDB` / `rocksdb/Demo*` | `CMakeLists.txt` 默认 OFF，`StartDeps.cpp`、`rocksdb_demo_test` | 待确认 |
| `/mhw` `/fileserver` `/download` `/about` | `AdminHttpRouter.cpp` | 待确认 |
| `demo/demo`、`asan/asan` | 只在 `AdminHttpRouter.cpp` 的 `/login` | 方案在 `docs/unfreeze/fixed_passwords.md`，代码没改 |
| `files/`、`static/cat.jpg` | 静态页和上传目录 | 待确认 |

### 阶段 2

新增 `base/Status.h` 的 `luna::base::Status` / `Result<T>`。`public_code` 仍是现有 `ERR_*` 字符串。`SessionStore::AcquireSessionStatus` 调用原来的 `AcquireSession`。`luna::db::StatusOf` 把 `GameDbMailClaimResult` 映过去，不改 `ClaimMailAttachments` 的返回值。`status_mapping_test` 退出码 0。其余 `bool + err` 接口没有迁。

### 阶段 3

依赖图在 `docs/module_dependencies.md`。`scripts/check_include_direction.py` 只打印不在允许列表里的边，退出码 0，没有进 CI。`IGameDbRepository` 挪到 `interfaces/`，旧头文件转包含。命名空间只落在新代码：`luna::base`（Status、LockWaitProbe）和 `luna::db`（仓储别名和 `StatusOf`）。没有给其余头文件加命名空间。

### 阶段 4

`docs/singletons.md` 写了口径：调用 1387，定义形态 84。没有拆除 `OpsMetrics::Instance()`。没有表征测试覆盖它的各个方法。

### 阶段 5

没有拆 SessionStore 或 MapRuntime。没有把 Lua 脚本文本迁出头文件。这两项都要先有逐字节或行为测试，这次没做。

`LockWaitProbe` 默认关闭。只有 `LUNASERVER_LOCK_WAIT_METRICS=1` 才往 stderr 打 `lock_wait`。默认不注册新的 Prometheus 名字。挂在 `MapRuntime::PublishPlayer`、`SessionStore::LogicInstanceIds`、`PlacementStore::SetLineStatusHook` 上，不改锁顺序。实例锁热路径没有包进去。

`CommandSpec` 表和 `GameRequest::BodyCase` 这次对过，49 对 49，没有缺行。未登记命令在请求时已经被 `FindCommandSpec` 返回空指针拒绝。没有把「缺表项就启动失败」做成默认行为，因为当前没有这样的缺项。

### 没有做

没有压测，没有集群级端到端，没有故障演练，没有编 Release，没有灰度。没有跑 gcov。没有修五个已知失败。干净的 `build-verify/` 没有为这轮再做一份。五个角色都在现有 `build/` 里增量编过，退出码 0，并已重启。`aoi_present_batch_reuse_test`、`status_mapping_test`、`event_loop_signal_quit_test` 退出码 0。有那条 smoke 请求之后，`metrics_name_snapshot_test` 退出码也是 0。

编译通过且上述三个新测试退出码为 0。五个已知失败没有重跑，预期仍是失败。

### 第三批

阶段 A 只建基线，没有改生产代码。正式集群已停。Redis 仍是 `127.0.0.1:6379`、前缀 `lunaserver:dev`，MySQL 仍是 `127.0.0.1:3306`、库 `metrics`。这两处数据按约定可以给测试改写。没有改 cnf，没有 `FLUSHALL`。

磁盘：清理前 `/` 已用 30G、剩 7.7G，`build/` 5.6G。停集群后删了 `build-asan/` 和 `build-tsan/`（各约 21M）。新目录 `build-unfreeze3/` 编完约 4.6G，当时剩余约 3.2G。确认五个角色二进制已经在新目录里之后，删了旧的 `build/`。现在 `build/test` 是指向 `build-unfreeze3/test` 的符号链接，不是一份 CMake 构建树。插桩目录 `build-cov/` 收完数字后已删。结束后剩余约 8.8G。

五个角色在 `build-unfreeze3` 的编译退出码都是 0。`gmake -k -j1` 的整体退出码是 2。没有编出可执行文件的目标：

| 目标 | 原因 |
|------|------|
| `gateway_disconnect_async_test` | 链接失败，缺 `SessionStore::Instance` / `MarkDisconnected`。和上一份干净构建相同 |
| `gateway_conn_race_test` | 链接失败，缺 `RedisPool`。和上一份相同 |
| `aoi_move_rotate_test`、`aoi_park_rotation_test` | 链接失败，缺 `AoiNoteMoveSilenceMs`。和上一份相同 |
| `player_transfer_test` | 编译失败，`game::LoginReq` 等类型不完整。和上一份相同 |
| `service_health_test` | 编译失败，找不到 `AuthServiceImpl.h`。和上一份相同 |
| `detach_join_test` | 编译失败，找不到 `SessionStore.h`。和上一份相同 |
| `reactor_integration_test` | 编译失败，找不到 `game.pb.h` 和 `ProtoFraming.h`。和上一份相同 |
| `session_store_test`、`reconnect_transaction_test`、`session_grace_cas_test`、`healthy_logic_refresh_test`、`placement_seed_tool` | 链接失败，`SessionStore.cpp:2381` 引用 `gameproto::ErrorCodeRetryable`，这些目标没链 `PublicError.cpp`。这是 `da636a3` 加上 `AcquireSessionStatus` 之后新出现的，上一份干净构建里它们能链上 |

`ctest -N` 100。标签 `unit` 70、`aoi` 13、`integration` 30、`known_failure` 5。比上一批多出来的是后来加的测试，不是这阶段新写的。

`ctest -L integration` 退出码 8。30 个里 23 个通过，7 个没过：

| 分类 | 用例 |
|------|------|
| 通过 | 其余 23 个 |
| 断言失败 | `mail_claim_integration_test`。仍是 `db_after == 1`、`bag_after == bag_before + 3`、`CountMailAssetRows(mail2) == 1` |
| 环境不满足 | `metrics_name_snapshot_test`。当时没有进程听 8080 |
| 链接失败，ctest 记为 Not Run | `session_store_test`、`reconnect_transaction_test`、`session_grace_cas_test`、`healthy_logic_refresh_test` |
| 编译失败，ctest 记为 Not Run | `player_transfer_test` |
| 崩溃 | 无 |

覆盖率用 `LUNASERVER_COVERAGE=ON` 只编了约定的 9 个目标。数字在 `docs/archive/refactor_logs/unfreeze3_stageA/coverage.txt`。能跑的结果里，`FriendStore.cpp` 行 55.79%（993 行）、分支 62.64%（2602）。`PlacementStore.cpp` 行 24.03%（1082 行）、分支 23.59%（2730）。`MapRuntime.cpp` 在 `map_runtime_aoi_test` 下行为 47.78%（923 行）、分支 50.82%（1334）；同一文件在 `aoi_present_slice_test` 下行为 24.92%、分支 20.84%。没有把两份 gcda 合成一个百分比。`SessionStore*` 没有 gcda，因为测试没链上。`AsyncMysqlGameDbRepository*` 也没有：插桩配置找到的 brpc 头里没有 `bthread/countdown_event.h`，`gamedb_mail_claim_test` 没编出来。全量构建里的 `gamedb_mail_claim_test` 是通过的，那次用的是 `scripts/build.sh` 带上的依赖前缀。

指标名：冷启动 249 个。同一条 `game_tcp_smoke_client 127.0.0.1 8081 register verify-metrics-1`（退出码 12）之后 261 个，和 `test/data/gateway_metric_names.txt` 一致。多出来的 12 个是 `lunaserver_conn_tx_bytes`、`lunaserver_error_code_total`、`lunaserver_tx_bytes_by_frame`，以及 `lunaserver_gateway_onmessage_total`、`lunaserver_gateway_onmessage_us_total`、`lunaserver_gateway_onmessage_us_p50`、`lunaserver_gateway_onmessage_us_p95`、`lunaserver_gateway_onmessage_us_p99`、`lunaserver_gateway_batch_frames_total`、`lunaserver_gateway_batch_frames_p50`、`lunaserver_gateway_batch_frames_p95`、`lunaserver_gateway_batch_frames_p99`。触发条件是这条会发出 hello 的 TCP 请求，不是进程刚起来。

五个角色没有各做一次「只起一个」的启动日志对照。这次是 `start_formal.sh` 把整套拉起来抓指标，然后又停掉。正式集群现在是停的。

本阶段没有改生产代码，所以没有新的 getenv、锁或信号差异。`AcquireSessionStatus` 造成的链接失败留到后面单独修测试的链接行，不混进别的改动。

编译通过且五个角色目标退出码为 0。integration 结果与上面的表一致，不是全绿。

### 第三批阶段 B

只改了四个测试的预期。生产代码没有改。`map_runtime_aoi_test` 只加了测试侧打印。

`auth_session_boundary_test`：`SendBySession` 找不到会话返回 `< 0`。原先写成 `!SendBySession(...)`，`-1` 的布尔值是真，取反之后断言失败。头文件写明 `1` 是已入队，`0` 是没入队。成功断言用 `> 0`，拒绝用 `< 0`。`0` 不会被当成发送成功。退出码 0。

`leave_pending_audit_test`：长步只要不少于 0.4 米就滑行，`move_speed` 是 400。同一毫秒里 `AdvancePresented` 把 dt 抬到 1 毫秒，只走 0.4 米，发不出 `op==3`。测试在 `Move` 之后把时钟推 250 毫秒再呈现。放弃上限仍从这一拍起算。没有 LEAVE 时 `FailLeaves` 仍是 0，断言会失败。退出码 0。

`aoi200_subscription_test`：只有 `AOI200-06` 失败过。人从 x=35 收到 x=2，`Move` 返回时呈现点还在远处。测试把时钟从 1000 推到 2000 再 `AdvancePresented`，然后才对快照。其余子项没改。退出码 0。

`phase2_transfer_snapshot_test`：没有改成先进图。人只导入了背包。断言改成 `BuildFullStateSnapshot` 返回 false，`ok==false`，错误码 `ERR_AOI_RESYNC_REQUIRED`，消息是 `snapshot not on this owner`，视野实体数为 0，背包仍是 2 项。退出码 0。

这四个通过之后，`known_failure` 去掉了它们。`ctest -N` 的标签仍是 `unit` 70、`aoi` 13、`integration` 30，`known_failure` 从 5 变成 1。`ctest -L known_failure` 只跑 `map_runtime_aoi_test`，退出码 8。

`map_runtime_aoi_test` 的调查，日志在 `docs/archive/refactor_logs/unfreeze3_stageB/map_runtime_aoi_test.log`：

```
probe before present aoi_x=2.000 x=35.000 vx=10.000 client_ms=4000
probe step=0 op=2 x=35.000 elapsed_ms=200
probe step=0 op=3 x=35.000 elapsed_ms=200
probe rate_limited=0 move_events=2 walked_x=35.000
```

第一次 `AdvancePresented` 就把呈现点从 2 积到权威点 35，同时发出 MOVE 和 LEAVE。`aoi_move_rate_limited` 增量是 0，不是发送节流。呈现坐标也没有停住。断言要的是 `(14, 35)` 里的中间点，这一步直接到了终点，所以 `walked_x < 35` 失败。

原因在时钟。测试把 `Move` 的服务器时间传成 4000。`AdvancePresented` 用 `NowMs()`，测试没冻结时钟时这是 `steady_clock` 距开机的毫秒。`last_present_ms` 被写成 4000 之后，dt 是整段开机时间，一步就钳到权威点（`MapRuntimePresent.cpp` 里 `vel * dt` 超过剩余距离就落到 `e.x`）。正式移动在 `GameLogicMap.cpp` 把 `NowMs()` 传进 `Move`，不是客户端时间。所以这不是生产缺陷。

最小改法在测试侧：用 `SetNowMsForTest` 和 `Move` 的时间走同一条时钟，按 200 毫秒往前推，再收集 `op==2` 的 `snapshot.x`。不要改 `MapRuntime`。这一步等确认，本阶段没有改断言。

关键字差异：没有新的 `getenv`、`LUNASERVER_`、`mutex`、`lock_guard`、`RunEvery`、`signal`。`git diff` 里出现的 `Instance(` 是原来的 `GatewayConnRegistry::Instance()`，只改了返回值比较。

没有重编五个角色。没有各起一次做启动日志对照。没有再跑覆盖率，生产代码没改，相对阶段 A 没有下降。正式集群仍是停的。`da636a3` 没有改写。

编译通过且上述四个测试退出码为 0。`map_runtime_aoi_test` 仍失败，FAIL 行仍是 `AOI position walks toward the destination`。

### 第三批阶段 C

没有改生产代码。缺口表在 `docs/archive/reports/coverage_gaps.md`。

链了 `SessionStore.cpp` 的测试缺 `gameproto::ErrorCodeRetryable`。给 `session_store_test`、`session_grace_cas_test`、`reconnect_transaction_test`、`healthy_logic_refresh_test`、`placement_seed_tool`、`player_transfer_test` 加上 `PublicError.cpp`。`PublicError.cpp` 还引用 `OpsMetrics` 和 `EncodeFrame`，所以一并加上 `OpsMetrics.cpp`、`ProtoFraming.cpp`，并把这些目标放进会带上 `AoiEvidence.cpp` 的名单。`healthy_logic_refresh_test` 原来已经有 `OpsMetrics.cpp` 和 `AoiEvidence.cpp`。`player_transfer_test` 仍然编不过，类型不完整，和阶段 A 一样。

这四个测试退出码都是 0：`session_store_test`、`session_grace_cas_test`、`reconnect_transaction_test`、`healthy_logic_refresh_test`。顶号、宽限清扫、没有 gateway claim 的清扫、Reconnect 的 Abort，原先的测试已经覆盖，这次是把它们跑起来。

新写的只有 `session_store_test` 末尾两段。`AcquireSessionStatus` 在 `player_id == 0` 时 `public_code` 为 `INVALID_ARG`，`StatusCode` 为 `kInternal`，不可重试。`CheckOnline` 在 `ONLINE` 时消息是 `online`；`MarkDisconnected` 之后宽限还在，消息是 `offline`。

覆盖率用带依赖前缀的 `build-cov3`，收完数字后删掉。同一条测试相对阶段 A 没有下降超过 2 个百分点。`SessionStore.cpp` 从没有 gcda 变成 `session_store_test` 行 49.18%（1832）、分支 51.83%（4534）。`PlacementStore.cpp` 的 `placement_store_test` 仍是行 24.03%、分支 23.59%。`FriendStore.cpp` 仍是行 55.79%、分支 62.64%。`MapRuntime.cpp` 的 `map_runtime_aoi_test` 仍是行 47.78%、分支 50.82%。`AsyncMysqlGameDbRepository` 仍然没有 gcda。Friend 和邮件没有新测试。

没有新增疑似缺陷。关键字没有新的 `getenv`、`LUNASERVER_`、`mutex`、`lock_guard`、`RunEvery`、`signal`。没有重编五个角色，没有各起一次做启动日志对照。正式集群仍是停的。

编译通过且上述 Session 测试退出码为 0。`map_runtime_aoi_test` 仍失败。`player_transfer_test` 仍编不过。

### 第三批阶段 D

生产代码只动了两类：已经由 `unique_ptr` 持有的 `new` 改成 `make_unique`，以及 `LUNASERVER_LOCK_WAIT_METRICS=1` 时多一份新的直方图。默认关闭，不增加已有指标名。协议、锁顺序、环境变量名都没有改。

`unique_ptr` 换成 `make_unique` 的位置：`AsyncLogging` 的缓冲和日志文件，`HttpContext` 的请求，`AoiLane`，`AuthService` 的 `brpc::Channel`，以及各角色 brpc `Server` / `Service`。释放顺序和原来一样，都是先丢掉旧对象再持有新的。

仍然用裸 `new` 的，注释里写了原因：

| 位置 | 原因 |
|------|------|
| `Epoller` 的 `epoll_event` 数组 | 析构先 `close` 再 `delete[]` |
| `TimerQueue::AddTimer` | 指针放进所属循环的集合，由那条线程 `delete` |
| `ConnectionPool` | 单例不 `delete`，避免退出时和已 detach 的线程抢条件变量。队列里的 `Connection*` 由入队和析构 `delete` |
| bRPC 的 `ctx` | 回调结束时由 bRPC `delete` |
| `GmAdmin::CrashUseAfterFree` | 故意先释放再写 |

`MapStaticData` 的 `shared_ptr<MapStaticData>(new MapStaticData())` 没改。那是两次分配，不是 `unique_ptr`。

`g_*`：匿名命名空间里的不动，包括 `g_main_loop`、`g_async_log`、`g_signal_quit` 和 `AoiEvidence` 里的表。跨文件还要留着的是 `g_process_role`、`g_game_port`（管理 HTTP）和 `g_logLevel`（日志宏）。这次没有收窄。

遗留项只补了表，没有删：

| 项 | 引用 | 建议去掉的版本 | 前置条件 |
|----|------|----------------|----------|
| `GameLogicForward` | `GameLogicBrpcServer.cpp` 仍注册 | 未定 | 确认网关和测试不再走这条 Forward |
| `WEBSERVER_ENABLE_ROCKSDB` / demo | `CMakeLists.txt` 默认关 | 未定 | 没有部署还开着 RocksDB |
| `/mhw` `/fileserver` `/download` `/about` | `AdminHttpRouter.cpp` | 未定 | 没有外部还在访问 |
| `demo/demo`、`asan/asan` | `AdminHttpRouter.cpp` 的 `/login` | 未定 | 先换可配置口令。方案在 `docs/unfreeze/fixed_passwords.md`，代码没改 |
| `files/`、`static/cat.jpg` | 静态页 | 未定 | 没有页面还引用 |

`bool` 加 `std::string *err` 仍留在原来的函数上，没有加新的 `Status` 适配。`IGameDbRepository` 的领取接口已经是 `GameDbMailClaimResult`，虚函数没换。边界上还在用这套写法的有 `SessionStore::ValidateToken` / `Kick`、`GatewayIdentity::Resolve` / `ClaimOrFail`、`BindAuthenticatedPlayer`、`MailService::Deliver`、`BrpcGameDbRepository` 的 `LoadPlayer` / `FriendOp`。内部的有 `MapStaticData::Parse`、`MapCatalog::LoadDirectory`、`FetchAuthorityPlacement`。现有 `CodeFor` 只认识一部分 `ERR_*`，给这些函数新造一套映射会变成另一套错误分类，所以停在清单。

`luna::runtime` 和 `luna::tcp` 没有新落文件。`MapRuntime::*` 必须留在现在的类上。`TcpConnection` 直接调用 `ParkProbe`、`SendBufV2`、`AoiStrip`，`PrometheusMetrics.cpp` 直接拼 `OpsMetrics`、`MapInstanceRegistry`、`MapLineView`。把这些 include 搬走会改调用或初始化顺序，所以反向依赖停在 `docs/module_dependencies.md` 的现有数字上，没有改。

锁等待：环境变量仍是 `LUNASERVER_LOCK_WAIT_METRICS`，只有值正好是 `1` 才采样。打开之后，除了原来的 stderr `lock_wait`，Prometheus 文本里会多出 `lunaserver_lock_wait_ms` 直方图（`_bucket`、`_sum`、`_count`）。关掉时这段文本是空的，不出现这些名字。`lock_wait_probe_test` 在打开开关后退出码 0，计数是 1。

五个角色在现有 `build-unfreeze3` 里增量编过，退出码都是 0。没有再做一份全新构建目录：磁盘只够一份完整构建。没有重跑 gcov。这次没有改 `SessionStore`、`PlacementStore`、`MapRuntime`、`FriendStore` 的分支。没有 perf。没有对五个角色发 `SIGTERM` 做启动日志对照：信号代码这次没改，也没有改信号之前的日志可以逐行比。正式集群仍是停的。

关键字：没有新的环境变量名，没有新的 `mutex` / `lock_guard` / `RunEvery` / `signal`。`getenv("LUNASERVER_LOCK_WAIT_METRICS")` 还是原来那一次读取。

编译通过且五个角色目标退出码为 0。`lock_wait_probe_test` 退出码为 0。默认不注册 `lunaserver_lock_wait_ms`。

### 第三批阶段 E

这一步只做 `OpsMetrics`。`RedisPool`、`MailStore`、`SessionStore`、`PlacementStore`、`MapRuntime`、`GameLogic` 还没动。

`ops_metrics_golden_test` 比较排序后的 `# HELP`、`# TYPE` 和指标名，不比较数值。文件是 `test/data/ops_metrics_prometheus_keys.txt`，517 行。`IncTcpConnect` 之后 `lunaserver_tcp_connect_total` 加 1，名字集合不变。退出码 0。接口加上之后再跑，名字集合仍和这份文件一致。

`IOpsMetrics` 放在 `OpsMetrics.h`。`OpsMetrics` 是 `final`，实现这些方法。`Instance()` 仍是函数里的静态对象，第一次用到才构造，没有提前创建，也没有改析构顺序。`BuildPrometheusMetricsText` 通过 `IOpsMetrics&` 取文本，引用的还是 `Instance()`。其余 124 处生产调用（改之前也是 124）仍直接写 `OpsMetrics::Instance()`。全库 `::Instance(` 口径仍是 1387。没有 `ForTest` 可删。

`gateway` 在 `build-unfreeze3` 里增量编过，退出码 0。没有重跑覆盖率。正式集群仍是停的。

接着只做了 `RedisPool`。`IRedisPool` 有 `Init`、`Shutdown`、`ready`、`active_leases`、`generation`、`Acquire`。`RedisPool` 实现它们，并且是 `final`。`Instance()` 仍是函数里的静态对象，第一次用到才构造。`RedisPool::Lease` 是 `RedisLease` 的别名，generation 不匹配就不还进新池，这条规则没改。`InitWithClientsForTest` 仍只在具体类上。`HealthProbe` 通过 `IRedisPool&` 借连接，对象仍是 `Instance()`。其余生产调用仍是 `RedisPool::Instance()`，前后都是 110 处。全库 `::Instance(` 仍是 1387。

`redis_pool_acquire_test` 用假客户端，退出码 0。末尾多了一次从接口借连接。`gateway` 又编过，退出码 0。

接着只做了 `MailStore`。`IMailStore` 有调用方用到的 27 个方法。`MailStore` 实现它们，并且是 `final`。`Instance()` 仍是函数里的静态对象。`Available`、`CountFavorites`、`LoadMailForUpdate` 没有调用方，没有放进接口。`MailService::Init` 通过 `IMailStore&` 做建表检查，对象仍是 `Instance()`。其余生产调用仍是 `MailStore::Instance()`，前后都是 115 处。全库 `::Instance(` 仍是 1387。

`mail_store_receipt_test` 不连数据库。领取回执编出来再解回去，非法文本解不出来。退出码 0。`gateway` 又编过，退出码 0。

接着只做了 `SessionStore`。`ISessionStore` 有调用方用到的方法。两个只给测试用的钩子没有放进接口。`SessionStore` 实现接口，并且是 `final`。`Instance()` 仍是函数里的静态对象。`KickResult`、转移入参、在线推送目标和公网存在感挪到了类外面，`SessionStore::` 下的名字是别名，字段没改。`BootstrapInitRedis` 通过 `ISessionStore&` 调用 `InitFromConfig`，对象仍是 `Instance()`。其余生产调用仍是 `SessionStore::Instance()`，前后都是 109 处。全库 `::Instance(` 仍是 1387。

`session_store_test` 在现有 Redis 上跑过，退出码 0。开头多了一次「还没 Init 时 Available 为 false」。`gateway` 又编过，退出码 0。

接着只做了 `PlacementStore`。`IPlacementStore` 有调用方用到的 32 个方法。`ReserveLine`、`ReserveDungeonEnter`、`public_map_capacity` 没有调用方，没有放进接口。`StateToString` 仍是静态函数。`PlacementStore` 实现接口，并且是 `final`。`Instance()` 仍是函数里的静态对象。`BootstrapInitRedis` 通过 `IPlacementStore&` 做 `InitFromSessionPrefix`，对象仍是 `Instance()`。其余生产调用仍是 `PlacementStore::Instance()`，前后都是 100 处。全库 `::Instance(` 仍是 1387。

`placement_store_test` 在现有 Redis 上跑过，退出码 0。开头多了一次「还没 Init 时 Available 为 false，默认租约 30 秒」。`gateway` 又编过，退出码 0。

接着只做了 `MapRuntime`。`IMapRuntime` 有调用方用到的 23 个方法。`ClearForTest`、`SetNowMsForTest` 仍只在具体类上。`MapRuntime` 实现接口，并且是 `final`。`Instance()` 仍是函数里的静态对象。`FullView` 挪到了类外面，`MapRuntime::FullView` 是别名，字段没改。`GameLogic::AdvancePresentedMotion` 通过 `IMapRuntime&` 调用 `AdvancePresented`，对象仍是 `Instance()`。其余生产调用仍是 `MapRuntime::Instance()`，前后都是 47 处。全库 `::Instance(` 仍是 1387。

`aoi_present_slice_test` 退出码 0。开头多了一次默认 `max_visible()` 是 200。`map_runtime_aoi_test` 仍是已知失败，断言没改。`gateway` 又编过，退出码 0。

接着只做了 `GameLogic`。`IGameLogic` 有调用方用到的 21 个方法。`GetItemCount`、`GetAssetVersion`、`IsAssetDirty`、`RollbackItemReward` 和两参数的 `BuildFullStateSnapshot` 没有放进接口。`ForTest` 钩子仍只在具体类上。`GameLogic` 实现接口，并且是 `final`。`Instance()` 仍是函数里的静态对象。`GameService::HandleFrame` 通过 `IGameLogic&` 调用 `Handle`，对象仍是 `Instance()`。其余生产调用仍是 `GameLogic::Instance()`，前后都是 29 处。全库 `::Instance(` 仍是 1387。

`asset_dirty_consistency_test` 退出码 0。开头多了一次「还没加载时 `GetPlayerAttributes` 为 false」。`gateway` 又编过，退出码 0。

### 第三批阶段 F

这一步只搬 `SessionStore` 的会话生命周期。`AcquireSession`、`AcquireSessionUnlocked`、`Login`、`Logout`、`BindConnection`、`MarkDisconnected`、`Validate`、`CheckOnline`、`LoadSession` 的方法体在 `SessionStoreLifecycle.cpp`，声明仍在 `SessionStore`。函数体和原来逐段相同。`NowUnixSec`、`GenHex`、`ParseU64`、`ParseI64` 在新文件里各有一份相同实现，原文件里的留给还没搬走的方法。`AcquireSessionStatus` 留在 `SessionStore.cpp`，仍调用 `AcquireSession`。

接着只搬了重连事务。`Reconnect` 的两个重载、`ReconnectSession`、`PrepareReconnect`、`CommitReconnect`、`AbortReconnect` 的方法体在 `SessionStoreReconnect.cpp`，声明仍在 `SessionStore`。这六段函数体和原来逐段相同。`NowUnixSec`、`GenHex`、`ParseU64` 在新文件里各有一份相同实现。

接着只搬了顶号和切线事务。两个 `Kick`、`BeginPlayerTransfer`、`CommitPlayerTransfer`、`AbortPlayerTransfer` 的方法体在 `SessionStoreKick.cpp`，声明仍在 `SessionStore`。这五段函数体和原来逐段相同。`RestorePreviousSession`、`UpdatePlayerRoute`、`GetPlayerRoute` 仍留在 `SessionStore.cpp`。`GenHex` 只还被 `Kick` 使用，所以从 `SessionStore.cpp` 拿掉，新文件里留着同一份实现。

接着只搬了清扫。`ExpireDueDisconnected`、`ExpireDueTransfers`、`ReclaimOrphanMapReservations`、`ReconcileGhostMapOccupancy`、`ExpireOnlineMissingGatewayClaim` 的方法体在 `SessionStoreSweep.cpp`，声明仍在 `SessionStore`。这五段函数体和原来逐段相同，函数里的 `static cursor` 还在原处。

接着把 `SessionStoreLua.h` 里的 18 段脚本迁到 `game/lua/session/kLua*.lua`。构建时 `scripts/embed_session_lua.py` 生成 `SessionStoreLuaEmbed.h`，嵌入字节和 `.lua` 文件相同。`session_lua_embed_test` 在仓库根目录对照这 18 个文件，退出码 0。`luac` 5.1.4 的 `-p` 对这 18 个文件都通过。

`PlacementStoreLua.h`、`PushReplayStore`、`GatewayIdentity`、`AuthTokenStore`，以及 `SessionStore.cpp` 和 `SessionStoreSweep.cpp` 里仍写在函数体内的脚本没有迁。

接着只抽 `MapRuntime` 的呈现推进。入口仍是 `MapRuntime::AdvancePresented`，原来就在 `MapRuntimePresent.cpp`。这一步把 `SyncVisibleSubject` 和 `SyncSubjectUnified` 也挪进这个文件，函数体和原来逐段相同。这两个函数自己不加锁。`AdvancePresented` 里的登记表锁和实例锁没改。`map_runtime_aoi_test` 仍是已知失败，断言没改。

接着只抽 LEAVE 补发的间隔。`LeaveRetryGapMs`、`ViewerLeaveBackoffMs`、`EnterRetryGapMs` 的函数体挪到 `MapRuntimeAoiPending.cpp`，和原来逐段相同。声明仍在 `MapRuntimeInternal.h`。这三份只做算术，自己不加锁。`RememberLeave`、`RetryPendingLeaves`、`RetryPendingEnters`、`NoteAoiWrite` 原来就在这个文件，没改。

接着只抽出口预算的每秒字节数。`EgressBudgetBytesPerSec` 和 `LegacyBudgetBytesPerSecWholeHost` 的函数体在 `AoiEgressBudget.cpp`，和原来逐段相同。声明仍在 `AoiMoveCoalesceLedger`。这两份只读环境配置并写原子缓存，不加锁。`Pick` 里按窗口扣字节的判定仍留在账本里。

接着把剩下的四项一起补上。

`OpsMetrics`、`RedisPool`、`MailStore`、`SessionStore`、`PlacementStore`、`MapRuntime`、`GameLogic` 的生产调用，凡是接口上有的方法，都先拿到接口引用再调用。对象仍是 `Instance()`，构造顺序没改。不在接口上的方法仍直接调具体类。生产代码里 `::Instance(` 仍是 1387。

`PlacementStoreLua.h` 的 18 段，以及 `PushReplayStore`、`GatewayIdentity`、`AuthTokenStore`、`SessionStore.cpp`、`SessionStoreSweep.cpp` 里的脚本，都迁到 `game/lua/` 下对应目录。构建时按原字节嵌入。`session_lua_embed_test` 退出码 0。`luac` 5.1.4 的 `-p` 对这 51 个 `.lua` 都通过。`PlacementStore.cpp` 和 `PlacementRecoveryScheduler.cpp` 里仍有脚本没迁。

`Pick` 的窗口扣减抽成 `DecideMoveBudgetLimit`，算术和副作用顺序与原来相同。`egress_enforce_test` 退出码 0。

`RestorePreviousSession`、`UpdatePlayerRoute`、`GetPlayerRoute` 在 `SessionStoreRoute.cpp`。配额、好友缓存和在线推送在 `SessionStoreSocial.cpp`。函数体和原来逐段相同。`session_store_test` 退出码 0。

`gateway` 又编过，退出码 0。

### 没有做

没有压测，没有集群级端到端，没有故障演练，没有编 Release，没有灰度。没有 perf。没有五个角色的 SIGTERM 对照。`PlacementStore.cpp` 和 `PlacementRecoveryScheduler.cpp` 里的 Lua 没有迁，也没有做语法检查。

编译通过且 `gateway`、`session_lua_embed_test`、`egress_enforce_test`、`session_store_test` 退出码为 0。

## include 方向（阶段 1，不搬家）

`scripts/check_include_direction.py` 按文件名解析 `#include "..."`。目标图之外的现有头文件在祖父名单里，只报告。新的反向边退出码是 1。lowlevel CI 会跑这个脚本。

`base/PrometheusMetrics.cpp` 不再包含 `MapInstanceRegistry.h` 和 `MapLineView.h`。分线指标仍由 `/metrics` 拼进同一位置，过滤规则在 `MapLineView::PrometheusTextForThisProcess()`。指标名没有改。

`tcp/TcpConnection.cpp` 对 `AoiStrip.h` 的包含还在，需先确认，发送路径没改。`HttpContext` 也还在 `TcpConnection` 里。

## 目录（阶段 2）

Gateway 登录和进图的手写 C++ 用 `git mv` 收到 `game/gateway/`。`game/lua/gateway/` 没动。`runtime/brpc/GatewayPushClient` 和 `GatewayPushServer` 留下，需先确认。

`runtime/aoi/`、`runtime/map/`、`runtime/health/` 分开。`MapRuntimeAoiPending.cpp` 在 `runtime/map/`。检查脚本把这三个子目录当成独立模块。原来的反向边按新模块名改写，没有新增 include。`gateway` 在两次搬家之后都重新链接过。

接着把阶段 2 留下的文件也归位。`GatewayPushClient` 和 `GatewayPushServer` 进 `game/gateway/`。`GameLogic*` 和 `GameService*` 进 `game/logic/`，`SessionStore*` 进 `game/session/`，`Friend*` 进 `game/social/`，`Mail*` 进 `game/mail/`，`PlacementStore*` 进 `game/placement/`，`Command*` 进 `game/command/`，`ProtoFraming*` 进 `game/framing/`。`runtime/` 根上的文件分别进 `config`、`transport`、`outbox`、`auth`、`protocol`、`metrics`。`game/lua/`、`PushReplayStore`、`TrustedPlayerId.h` 和已提交的 `*.pb.*` 没动。`IGameDbRepository.h` 转接头仍在 `runtime/` 根上。

## interfaces（阶段 3）

`interfaces/` 加进头文件搜索路径，排在 `runtime/` 前面。`IGameDbRepository` 的权威声明仍在 `interfaces/`，转接头还在。`ITransport` 的契约进 `interfaces/`，`SessionHandle` 和 `ReplySink` 没跟着搬。`IServiceRegistry` 的抽象类进 `interfaces/`，`StaticServiceRegistry` 仍在 `runtime/discovery/`。`IOpsMetrics`、`IRedisPool`、`IMailStore`、`ISessionStore`、`IPlacementStore`、`IMapRuntime`、`IGameLogic` 仍写在各自的实现头里。`Instance()` 没改。

## protobuf 生成物（阶段 4）

CMake 用 protoc 把 `proto/` 写到构建目录的 `generated/proto/`。Lua 嵌入头仍在 `generated/` 根上。源码树里的 `*.pb.cc` / `*.pb.h` 不再提交。`.proto` 的消息定义没有改。

## 文档归档（阶段 5）

顶层 `*_progress.md` 和 `three_phase_remediation_steps.md` 进了 `docs/archive/progress/`。没有现行入口引用的一次性审计进了 `docs/archive/reports/`。`urgent_minimum_stable_fix_phase3_progress.md` 在当前树里已经不存在。`docs/server_movement_loadtest_report.md` 和 `docs/login_burst_capacity_report.md` 仍留在顶层。没有改服务端代码，也没有改正式默认。

## Placement Lua

上面写过 `PlacementStore.cpp` 和 `PlacementRecoveryScheduler.cpp` 里还有脚本没迁。那是当时的记录。现在这两处的 Redis Lua 都在 `game/lua/placement/`，构建时按原字节嵌入。脚本字节、KEYS/ARGV 和返回值处理没有改。

## AoiEvidence 拆文件

`WritePrometheusAcceptCounters`、`WritePrometheusMoveAndLeave`、`WritePrometheusConnSamples` 和 `AoiEvidenceWritePrometheus` 的函数体挪到 `runtime/aoi/AoiEvidencePrometheus.cpp`。计数器和采样缓冲仍在 `AoiEvidence.cpp`，经 `AoiEvidenceDetail.h` 给两份实现共用。公开声明、锁和指标名没有改。`AoiEvidence.cpp` 从约 1610 行减到约 1140 行。

## 文档路径（对照 8b7d9f5 之后）

`8b7d9f5` 已删除 `db/GameDbStatus.h`、`runtime/IGameDbRepository.h`、`runtime/transport/ITransport.h`、别名脚本和 `files/a.txt` 到 `files/d.txt`。上文里「转接头还在」「`GatewayPush*` 留在 `runtime/brpc/`」「已提交的 `*.pb.*` 没动」「`HttpContext` 还在 `TcpConnection` 里」是当时的记录，对照后来的提交已经过时。开关名字和默认值没有因为这次路径收口而改写。
