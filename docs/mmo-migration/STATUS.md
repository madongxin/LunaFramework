# STATUS — LunaServer 迁移进度

> 进程名已从 `world` 改为 `globalservice`。下面若还出现旧二进制名，只作历史记录，启动请用 `./build/test/globalservice`。

> 更新：2026-09-06
> 正式基线：`docs/mmo-distributed-architecture.md`
> 全阶段路线图：`docs/archive/LunaServer_Cursor_All_Phases.md`
> 场景施工：`docs/mmo-migration/scene-management-construction.md`（P0 + P1 LINE 已落地）
> 工程名：**LunaServer**（原 CppWebServer）

## 当前阶段

**`LunaServer_Cursor_All_Phases` 阶段 3 — 鉴权 / 所有权 / 安全 / 运维：本轮已落地（见 `PHASE3_STATUS.md`）。**
阶段 0–2 见对应 `PHASE*_STATUS.md`。正式模式请设 `LUNASERVER_FORMAL=1`。

## 阶段 0–6

- 已完成（见历史 STATUS / DECISIONS）

## 阶段 7 本轮完成

- [x] `apps/ServerBootstrap` + `gateway|gamelogic|world|session|gamedb`；`server role=*` 复用同一 Bootstrap
- [x] `session.proto` + `SessionBrpcServer`；配置 `session_addrs` 时走 Session RPC
- [x] `gamedb.proto` + `GameDbBrpcServer` + `BrpcGameDbRepository`
- [x] 可选 etcd（prefix=`lunaserver`）/ NATS / `ssl_enable`
- [x] runbook + `scripts/run_midterm_local.sh`

## 验证

```bash
./scripts/build.sh Debug
./scripts/test.sh unit
./scripts/run_midterm_local.sh
./scripts/run_version_local.sh
```

## 本版产品目标（可运营切片）

- [x] `gateway` / `gamelogic` / `gamedb` 多开（`logic_addrs` / `gamedb_addrs` + `player_id % N`；Gateway 多端口实例）
- [x] 玩家注册（`Register` → `player_account`）与登录上线
- [x] 下线：`Logout` 经 Session RPC；断线 `FlushBag` 刷道具队列
- [x] 发邮件 / 发道具 / 存库（既有路径 + 登录加载背包聚合）
- [x] **登录边界修正（2026-08-07）：** Gateway 编排 `Auth → AcquireSession → BindPlayer`；GameLogic 拒收 Login 凭证；`GatewayPushService`；`IServiceRegistry`；拓扑见 `docs/mmo-migration/topology-auth-session.md`

验证：`./scripts/run_version_local.sh`（2×gateway + 2×logic + 2×gamedb + Register→Login）
`./scripts/test.sh unit`（含 `auth_session_boundary_test`）

## 角色

正式一键启动（常驻多开：2×gateway + 2×logic + 2×gamedb）：

```bash
./scripts/build.sh Debug
./scripts/start_formal.sh    # 客户端连 Host + Port0=8081 或 Port1=8083
./scripts/stop_formal.sh
```

手动：

```bash
./build/test/session 8092 8401
./build/test/gamedb 8093 8501
./build/test/globalservice 8092
./build/test/gamelogic 8090 8201
./build/test/gateway 8080 8081
./build/test/server all 8080 8081
```
