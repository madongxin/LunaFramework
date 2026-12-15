# LunaFramework 源码阅读路线

先用一个请求串起入口、执行线程和状态归属。涉及登录或断线时，对照[拓扑与会话约束](../mmo-migration/topology-auth-session.md)。涉及分线和副本时，先看[场景建设说明](../mmo-migration/scene-management-construction.md)。

按职责找文件、核对调用方向和本轮暂缓事项时，参见[模块边界与变更范围](module-boundaries.md)。

## 配置代码跳转

用 VS Code Remote - SSH 打开 Linux 仓库根目录。clangd 使用 Linux 上的 GCC、系统头文件和生成的 protobuf 头。项目的 [.clangd](../../.clangd) 指定与工程一致的 C++17，模块宏和头文件搜索路径从编译数据库读取。请只启用一个 C++ 语义引擎。

- 已有构建时，先检查 `build/compile_commands.json` 和 `build/generated/proto/game.pb.h`。默认构建会把编译数据库同步到根目录。只阅读时无需为了启动 IDE 重编服务。
- clangd 找不到头文件时，在 VS Code 的 clangd 输出里核对实际编译命令。使用其他构建目录时，用 `--compile-commands-dir` 指向该目录。不要把带 Linux 绝对路径的数据库直接交给 Windows 编译器。
- 小内存服务器可在个人工作区把 clangd 参数设为 `-j=1`，编译时暂停语言服务。需要降低常驻内存时可在个人 clangd 配置使用 `Index.Background: Skip`，代价是跨文件引用结果可能不全。仓库保留完整索引。
- 用 F12 找定义，Shift+F12 找引用，Alt+左箭头返回。异步调用先找任务提交点，再找回调和失败退出分支，普通调用层级不能完整展示跨线程路径。

### Linux 远端的头文件排查

如果 GCC 构建成功，clangd 却提示找不到 `stdarg.h`，先检查 clangd 安装是否包含配套的内置头目录。优先使用与 clangd 版本匹配的资源包。当前 GCC 11 环境可临时在远端工作区的 `clangd.arguments` 加入 `--resource-dir=<目录>`，目录使用下列命令的输出，先确认其中有 `include/stdarg.h`。

```bash
dirname "$(g++ -print-file-name=include)"
```

只在当前工作区配置该路径。切换工具链后重新检查。打开 [好友申请](../../db/stores/FriendRequestStore.cpp)，从 `ConnectionPool` 跳转到定义，确认诊断列表没有头文件错误。若 `clangd --check` 仅在 `ExtractFunction` 上提示选区缺少循环上下文，单独查看具体诊断，避免把含有 `break` 或 `continue` 的片段脱离循环提取。

## 从入口跟到状态

| 想看什么 | 阅读顺序 | 重点 |
|---|---|---|
| 进程启动 | [ServerBootstrap](../../apps/ServerBootstrap.cpp) → [StartRoles](../../apps/bootstrap/StartRoles.cpp) | 从 `RunServer` 进入 `BootstrapStartRoleServices`，区分角色启动和公共初始化 |
| 登录 | [gateway::Login](../../game/gateway/auth/GatewayLogin.cpp) → [GatewayAuthClient](../../game/gateway/clients/GatewayAuthClient.cpp) → [GatewaySessionClient](../../game/gateway/clients/GatewaySessionClient.cpp) → [GatewayLogicClient](../../game/gateway/clients/GatewayLogicClient.cpp) → [GameLogicPlayerBinding](../../game/logic/rpc/GameLogicPlayerBinding.cpp) | Gateway 依次编排 AuthService.Login、SessionService.AcquireSession、GameLogic.BindPlayer。Auth 与 Session 共进程，GameLogic 不接收账号凭证 |
| 消息分发 | [OnMessage](../../game/gateway/tcp/GameTcpGatewayOnMessage.cpp) → [命令规格](../../game/command/CommandSpec.cpp) → [RPC 调度](../../game/logic/rpc/GameLogicDispatch.cpp) → [玩法入口](../../game/logic/GameLogic.cpp) | 先区分 Gateway 本地、GlobalService 和 GameLogic 路径。进入调度后看 Fence、序号窗口和串行队列 |
| 移动与同步 | [MapRuntimeMove](../../runtime/map/MapRuntimeMove.cpp) → [可见集合](../../runtime/map/MapRuntimeInterest.cpp) → [待发事件](../../runtime/map/MapRuntimeAoiPending.cpp) → [GameLogicPush](../../game/logic/rpc/GameLogicPush.cpp) | 区分地图状态与下发目标。PushBatch 按 gateway_instance_id 定向发送 |
| 断线和迁移 | [绑定与解绑](../../game/logic/rpc/GameLogicPlayerBinding.cpp) → [会话重连](../../game/session/SessionStoreReconnect.cpp) → [迁移快照](../../game/logic/rpc/GameLogicMigration.cpp) | 断线进入宽限期。对照解绑原因及迁移冻结状态，避免把 MarkDisconnected 当成 Logout |
| 战斗 | [GameLogicCombat](../../game/logic/GameLogicCombat.cpp) → [技能结算](../../runtime/combat/CombatWorldSkills.cpp) → [周期更新](../../runtime/combat/CombatWorldTick.cpp) | 从 CastPlayerSkill 和 Tick 两个入口分别追踪伤害、掉落和回写。共享状态仍在同一个 CombatWorld 中 |

## 从业务追到存储

- 好友申请从 [服务处理器](../../game/logic/ServiceCommandDispatch.cpp) 的 `FindFriendHandler` 开始。进入 GameDB 后，从 [FriendStore::Execute](../../db/stores/FriendStore.cpp) 分别跳到[申请处理](../../db/stores/FriendRequestStore.cpp)和[好友关系维护](../../db/stores/FriendRelationStore.cpp)。对照同一操作中回滚、错误填充和幂等记录的顺序。
- 邮件领取同时检查 [RPC 调度](../../game/logic/rpc/GameLogicDispatch.cpp) 的异步分支和 [MailServiceClaim](../../game/mail/MailServiceClaim.cpp)。检查领取回执时看 [MailClaimReceipt](../../game/mail/MailClaimReceipt.cpp)。
- 资产从 [GameDbAssetStore](../../db/stores/GameDbAssetStore.cpp) 看查询，从 [GameDbAssetMutation](../../db/stores/GameDbAssetMutation.cpp) 看变更，从 [GameDbAssetSnapshot](../../db/stores/GameDbAssetSnapshot.cpp) 看整包保存。注意 `GrantItemsOnConnection` 复用外部事务，不要把不同操作的提交失败处理视为同一种策略。

## 修改前后如何核对

新增命令先核对 [GameRequest](../../proto/game.proto) 与 [独立测试清单](../../test/CommandContract.h)，再看 [路由检查](../../test/command_route_table_test.cpp) 和 [身份、分发测试](../../test/phase1_correctness_test.cpp)。将模块依赖与 [CMake 模块清单](../../cmake/LunaModules.cmake)、[测试目标](../../test/CMakeLists.txt) 对照。

在服务器上逐条执行，任一步失败就先检查日志。构建与测试不能并行。

```bash
python3 scripts/check_include_direction.py
LUNASERVER_JOBS=1 ./scripts/build.sh Debug
./scripts/test_unit.sh
./scripts/run_version.sh
```

包含检查关注 `new_disallowed_includes 0`。单测以 `test_unit.sh PASS` 结束。依赖 MySQL 或 Redis 的集成测试另需隔离环境。版本脚本只读构建目录，不能用来判断运行中进程是否已部署。更多入口见[脚本说明](../../scripts/README.md)。
