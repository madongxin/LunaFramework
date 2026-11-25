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

1. **ParkForGrace**：`PlacementStore::ParkForGrace` 仅有声明/定义（`game/PlacementStore.h` / `.cpp`），全仓库 `ParkForGrace(` 无其它调用点；文档 `docs/perf_audit/36_*`、`37_*` 有叙述。阶段 4 删除前再全仓确认（含客户端/脚本）。
2. **ServerBootstrap.cpp（313 行）**：阶段 1 是否仍需按“进程角色”再拆，或视为已拆完只整理 `apps/bootstrap/`。
3. **全量 build 的 `player_mail_send_test` 链接失败**：是否算历史债/CMake 漏链；阶段 0–5 **不修**，只要求整理不扩大失败面。
4. **函数行数启发式**：多行签名/宏/头文件内联可能导致遗漏或偏差；阶段 2 以人工打开文件为准。

### 阶段 0 未改及原因

- 未修任何失败测试 / 链接错误（基线如实记录）。
- 未跑 Unity EditMode（无编辑器）。
- 未开始拆文件或提取函数（等待“现在做阶段 N”）。
