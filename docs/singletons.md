# 单例

## 口径

在 `apps/` `base/` `db/` `game/` `http/` `log/` `redis/` `runtime/` `tcp/` `timer/` 里搜索 `::Instance(`，跳过 `*.pb.*`、`test/`、`docs/`、`.deps/`。

- 调用：1387 处，110 个文件。
- 定义形态 `&Type::Instance()`：84 处。

提示里的「约 62 个定义、约 1373 次调用」和这次不是同一把尺子。1373 接近这次的调用数。

## OpsMetrics

`IOpsMetrics` 只列调用方用到的方法。`OpsMetrics` 实现它，并且是 `final`。`Instance()` 仍是函数内的静态对象，第一次调用时构造，顺序没改。

生产代码里 `OpsMetrics::Instance(` 这次前后都是 124 处。`BuildPrometheusMetricsText` 改成先拿到 `IOpsMetrics&`，对象仍是 `Instance()`。其余调用点还没替换。没有 `ForTest` 可删。

`IRedisPool` 同样只列调用方用到的方法。`RedisPool` 是 `final`。`Instance()` 仍是函数内静态对象。`RedisPool::Lease` 现在是 `RedisLease` 的别名，租约的归还规则没改。`InitWithClientsForTest` 仍留在具体类上，现有假客户端测试还用它。`HealthProbe` 通过 `IRedisPool&` 借连接，对象仍是 `Instance()`。生产代码里 `RedisPool::Instance(` 前后都是 110 处。

`IMailStore` 只列调用方用到的方法。`MailStore` 是 `final`。`Instance()` 仍是函数内静态对象。`Available`、`CountFavorites`、`LoadMailForUpdate` 没有调用方，没有放进接口。`MailService::Init` 通过 `IMailStore&` 做建表检查，对象仍是 `Instance()`。生产代码里 `MailStore::Instance(` 前后都是 115 处。

`ISessionStore` 只列调用方用到的方法。`SetAfterGraceLoadHookForTest` 和 `ForceExpireGraceFromStaleLocalForTest` 仍只在具体类上。`SessionStore` 是 `final`。`Instance()` 仍是函数内静态对象。`KickResult`、转移参数、在线推送目标和公网存在感这几个类型挪到了类外面，`SessionStore::` 里的名字是别名。`BootstrapInitRedis` 通过 `ISessionStore&` 做 `InitFromConfig`，对象仍是 `Instance()`。生产代码里 `SessionStore::Instance(` 前后都是 109 处。

`IPlacementStore` 只列调用方用到的方法。`ReserveLine`、`ReserveDungeonEnter`、`public_map_capacity` 没有调用方，没有放进接口。`StateToString` 仍是静态函数。`PlacementStore` 是 `final`。`Instance()` 仍是函数内静态对象。`BootstrapInitRedis` 通过 `IPlacementStore&` 做 `InitFromSessionPrefix`，对象仍是 `Instance()`。生产代码里 `PlacementStore::Instance(` 前后都是 100 处。

`IMapRuntime` 只列调用方用到的方法。`ClearForTest`、`SetNowMsForTest` 仍只在具体类上。`MapRuntime` 是 `final`。`Instance()` 仍是函数内静态对象。`FullView` 挪到了类外面，`MapRuntime::FullView` 是别名。`GameLogic::AdvancePresentedMotion` 通过 `IMapRuntime&` 调用 `AdvancePresented`，对象仍是 `Instance()`。生产代码里 `MapRuntime::Instance(` 前后都是 47 处。

`IGameLogic` 只列调用方用到的 21 个方法。`GetItemCount`、`GetAssetVersion`、`IsAssetDirty`、`RollbackItemReward` 和两参数的 `BuildFullStateSnapshot` 没有放进接口。`ForTest` 钩子仍只在具体类上。`GameLogic` 是 `final`。`Instance()` 仍是函数内静态对象。`GameService::HandleFrame` 通过 `IGameLogic&` 调用 `Handle`，对象仍是 `Instance()`。生产代码里 `GameLogic::Instance(` 前后都是 29 处。

全库 `::Instance(` 口径仍是 1387。阶段 F 开始搬 `SessionStore`：生命周期方法体在 `SessionStoreLifecycle.cpp`，声明仍在 `SessionStore`。重连、顶号、清扫和 Lua 还没搬。

## 初始化

不改现有 `Instance()` 的构造顺序。`g_main_loop` 仍是信号处理器能看见的原始指针，不收进会析构的对象。
