# 模块边界与变更范围

从[源码阅读路线](code-reading-guide.md)跟到业务入口后，按下表找到实际处理代码。同一类分布在多个编译单元时，仍共用原有实例、锁和生命周期。

## 进程入口和业务分发

| 要查的问题 | 入口 | 下一步 |
| --- | --- | --- |
| 服务何时启动、退出 | [apps/bootstrap](../../apps/bootstrap/) | StartRoles 负责角色装配，GracefulShutdown 协调退出。HTTP 路由和监控采集归 [apps/admin](../../apps/admin/) |
| 管理请求如何处理 | [AdminHttpRouter](../../apps/admin/AdminHttpRouter.cpp) | 监控 API 看 MonitorApiRoutes，运维操作看 AdminOperations，采集与实例清单看 ClusterMonitorScrape 和 ClusterMonitorInventory |
| 一帧在哪儿处理 | [GameTcpGatewayOnMessage](../../game/gateway/tcp/GameTcpGatewayOnMessage.cpp) | DispatchOneFrame 决定分流顺序。握手、心跳、推送确认看 [ControlFrames](../../game/gateway/tcp/GameTcpGatewayControlFrames.cpp)，认证帧看 [AuthFrames](../../game/gateway/tcp/GameTcpGatewayAuthFrames.cpp) |
| 如何查操作结果 | [SessionStoreOperations](../../game/session/SessionStoreOperations.cpp) | 按 operation_id 查占位和结果。重连事务在 SessionStoreReconnect，宽限期到期判断在 SessionStore |
| 如何定位邮件请求 | [game/mail](../../game/mail/) | 查询看 MailServiceQuery，单封状态看 MailServiceFlags，批处理看 MailServiceBatch，领取与发送分别看 MailServiceClaim 和 MailServiceSend |

## 按目录定位请求

- [Gateway](../../game/gateway/) 的 tcp 负责拆帧和分流，conn 管理连接状态，auth 编排认证与重连，scene 编排地图操作，clients 管理下游调用，push 处理定向推送。先从 [GatewayAuth.h](../../game/gateway/auth/GatewayAuth.h) 找入口，再到 [GatewayLogin.cpp](../../game/gateway/auth/GatewayLogin.cpp) 看登录各阶段。
- 服务端入口分别在 [Session 与 Auth](../../game/session/rpc/)、[GameLogic](../../game/logic/rpc/)、[GlobalService](../../game/global/rpc/)、[GameDB](../../game/gamedb/rpc/) 和 [邮件](../../game/mail/brpc/)。Auth 与 Session 使用独立服务接口。通道与命名工具在 [runtime/brpc](../../runtime/brpc/)。
- [db/mysql](../../db/mysql/) 管理数据库连接，[db/repo](../../db/repo/) 提供仓储实现，[db/stores](../../db/stores/) 处理业务数据，[db/audit](../../db/audit/) 记录审计信息。

## 同一个 GameDB 请求的两端

从调用端的方法名跳到服务端同名 RPC，再沿服务端调用追踪持久化。客户端负责选择通道和解释响应，服务端负责接收请求并调用存储逻辑。

| 请求 | 客户端 | 服务端 |
| --- | --- | --- |
| 资产、库存、操作结果和快照 | [BrpcGameDbAssets](../../db/repo/BrpcGameDbAssets.cpp) | [GameDbServiceAssets](../../game/gamedb/rpc/GameDbServiceAssets.cpp) |
| 玩家档案、摘要和安全位置 | [BrpcGameDbProfiles](../../db/repo/BrpcGameDbProfiles.cpp) | [GameDbServiceProfiles](../../game/gamedb/rpc/GameDbServiceProfiles.cpp) |
| 账号查询和注册 | [AuthServiceImpl](../../game/session/rpc/AuthServiceImpl.cpp) | [GameDbServiceImpl](../../game/gamedb/rpc/GameDbServiceImpl.cpp) |
| 邮件附件领取和好友请求 | [BrpcGameDbRepository](../../db/repo/BrpcGameDbRepository.cpp) | [GameDbServiceImpl](../../game/gamedb/rpc/GameDbServiceImpl.cpp) |

## 地图呈现与可观测性

- [MapRuntimePresent](../../runtime/map/MapRuntimePresent.cpp) 推进呈现并汇总扫描统计。[MapRuntimeSync](../../runtime/map/MapRuntimeSync.cpp) 从 SyncPresentedPose 进入，沿已有配置选择同步路径。
- [AoiEvidence](../../runtime/aoi/AoiEvidence.cpp) 保留通用计数、追踪和测试重置。连接拥塞样本看 [AoiSocketEvidence](../../runtime/aoi/AoiSocketEvidence.cpp)，离场失败、恢复与放弃记录看 [AoiLeaveEvidence](../../runtime/aoi/AoiLeaveEvidence.cpp)。共享状态声明仅供 runtime/aoi 内部实现使用。
- 从 [OpsMetrics](../../runtime/metrics/OpsMetrics.cpp) 的 PrometheusText 查看输出顺序。AOI 投递和背压看 OpsMetricsAoi，采样回调、好友指标和存储直方图看 OpsMetricsRuntime。ops_metrics_golden_test 检查名称集合和连接计数递增，告警规则另由 prometheus_alert_rules_test.py 检查。

## RPC 传输与业务边界

| 组件 | 调用方和职责 | 当前归属与后续处理 |
| --- | --- | --- |
| [BrpcTransport](../../game/gateway/clients/BrpcTransport.cpp) | [StartRoles](../../apps/bootstrap/StartRoles.cpp) 初始化传输实现。PostPlayerRequest 依据粘性路由转发到 GameLogic 或 GlobalService，回调更新 Gateway 连接绑定 | 随 Gateway 客户端维护，继续实现 ITransport。跨进程转发仍由 [GameRequestTransport](../../runtime/transport/GameRequestTransport.h) 暴露给调用方 |
| [SessionRpcClient](../../runtime/brpc/SessionRpcClient.cpp) | Gateway 绑定与断线通知、Logic 路由更新、Mail 收件人路由查询、地图租约续期共用 | 保留在共享目录。迁移前需逐一核对各进程的初始化、旧 RPC 兼容路径和会话幂等约束，避免并入仅供 Gateway 使用的客户端 |
| [HealthProbe](../../runtime/health/HealthProbe.cpp) | Auth 的 GameDB 探测通过回调接入，网关就绪检查仍直接读取 GatewayRpcChannels | 现有依赖保留。以后调整回调时先覆盖启动阶段探针未安装和下游不可用两种场景 |
| [MapLeaseKeeper](../../runtime/map/MapLeaseKeeper.cpp) | [PeriodicTasks](../../apps/bootstrap/PeriodicTasks.cpp) 安装远程心跳回调，续租还需读取 PlacementStore | 保持既有远端和本地分支，变更前需验证所有权变化、续租失败和空地图释放 |

依赖报告还显示 Logic 与 Mail 双向引用。Logic 分发邮件请求，Mail 领取涉及玩家资产，发送使用 GameLogicPush 定向通知。后续如需分离，先覆盖领取回执、资产版本冲突和离线通知场景，保留事务与投递顺序。

## 检查业务目录依赖

运行 [包含方向检查](../../scripts/check_include_direction.py)，在 game_submodule_edges 查看不同业务目录之间的直接引用次数。检查覆盖双引号形式的本地头文件，无法推断间接依赖或运行时调用。目录移动后也要检查 [阅读路线](code-reading-guide.md) 的链接。

- Session 不直接包含 Logic 头，GameDB 不直接包含 Gateway 头。
- Gateway 的 tcp 子目录限本模块使用，其他模块可使用推送客户端。
- 跨模块禁止引入 rpc 或 brpc 下以 Impl、Internal、Server 结尾的实现头。推送接口等公开头按原路径使用。
- [隔离测试](../../test/game_include_direction_test.py) 校验允许和禁止的引用，违规时检查脚本会报告源文件、行号和目标路径并返回非零。

## 本轮暂缓的变更

| 范围 | 保持的约束 | 重新评估的条件 |
| --- | --- | --- |
| 网络与进程 | 保留 Reactor、bRPC、C++17 和当前进程拓扑。Auth 与 Session 同进程，认证不创建会话，GameLogic 不接收凭证 | 有可复现瓶颈或明确部署需求时单独评审 |
| 登录与路由 | Gateway 依次调用 AuthService.Login、SessionService.AcquireSession、GameLogic.BindPlayer。断线只进入宽限期。PushBatch 按 gateway_instance_id 单发。正式模式失败关闭，未知逻辑节点不回退 | 会话、路由或协议需求变化时先评估兼容性和回滚路径 |
| 重试、事务与数据 | Channel 保持 max_retry = 0。保留既有应用重试路径，冻结有争议的重试点。维持 Fence、Lua、SQL 及事务顺序 | 获得单独授权并有幂等、超时和回滚用例后再调整 |
| AOI 和构建 | 保持预算、优先级、订阅算法、静态库边界及编译参数。协议拆分和全库换行符转换继续暂缓 | 用负载数据或增量构建记录证明收益，再单独确定范围 |

新增实现时在 [CMakeLists.txt](../../CMakeLists.txt) 或 [LunaModules.cmake](../../cmake/LunaModules.cmake) 中沿用原目标，核对 bRPC 源文件及对齐选项。每步依次执行 `python3 scripts/check_include_direction.py`、`LUNASERVER_JOBS=1 ./scripts/build.sh Debug`、`./scripts/test_unit.sh`。单测结果不代表已完成正式环境联调。
