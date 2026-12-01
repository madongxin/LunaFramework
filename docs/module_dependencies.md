# 模块 include 方向

口径：在 `apps/` `base/` `db/` `game/` `http/` `interfaces/` `log/` `redis/` `runtime/` `tcp/` `timer/` 里，按被包含文件的 basename 把 `#include "..."` 归到这些目录。`runtime/` 的 `aoi`、`map`、`health`、`config`、`transport`、`outbox`、`auth`、`protocol`、`metrics` 单独成模块。跳过作为源文件的 `*.pb.cc` / `*.pb.h`。作为目标的 `*.pb.h` 计入。同一模块内的引用不算。源码树里找不到的头文件（构建目录里的 Lua 嵌入头、第三方、`rocksdb/`）不计入，也不导致失败。

`interfaces/` 在头文件搜索路径里，并且排在 `runtime/` 前面。`IGameDbRepository.h` 和 `ITransport.h` 记到 `interfaces/`。`runtime/IGameDbRepository.h` 和 `runtime/transport/ITransport.h` 仍是转接头。`IServiceRegistry.h` 先命中 `runtime/discovery/`，因为 `StaticServiceRegistry` 还写在那里；抽象类的正文在 `interfaces/IServiceRegistry.h`。

`runtime/` 下按子目录识别的模块还有 `config`、`transport`、`outbox`、`auth`、`protocol`、`metrics`。`runtime/brpc/` 和 `runtime/discovery/` 仍算 `runtime`。`runtime/` 根上只留 `IGameDbRepository.h` 转接头。

玩法 C++ 在 `game/logic/`、`game/session/`、`game/social/`、`game/mail/`、`game/placement/`、`game/command/`、`game/framing/`。网关推送和登录、进图都在 `game/gateway/`。`game/lua/`、`PushReplayStore`、`TrustedPlayerId.h` 仍在 `game/` 根上。`*.pb.h` 记到 `generated`，由构建目录的 `generated/proto/` 提供，不再放在源码树。

数字是这次扫描的结果。`game` 对运行时子目录的引用是允许方向，例如 `game` → `runtime` 66、`game` → `aoi` 40、`game` → `map` 53、`game` → `config` 43、`game` → `transport` 48。

- `game` → `db` 70
- `game` → `base` 52
- `game` → `log` 39
- `game` → `redis` 18
- `game` → `tcp` 14
- `runtime` → `game` 20
- `db` → `runtime` 2
- `db` → `game` 4（`MailStore.h`、`MailTypes.h`、`SessionStore.h`、`GatewayConfigPath.h`）
- `db` → `generated` 4、`runtime` → `generated` 17、`game` → `generated` 47
- `db` → `config` 4、`db` → `metrics` 2、`db` → `protocol` 1
- `tcp` → `aoi` 1（`AoiStrip.h`）
- `tcp` → `config` 2（`MoveSendConfig.h`、`NetIoEnvConfig.h`）
- `tcp` → `transport` 2（`SendBufV2.h`、`ParkProbe.h`）
- `base` → `metrics` 1（`base/PrometheusMetrics.cpp` 的 `OpsMetrics.h`）
- `runtime` → `tcp` 1
- `tcp` → `http` 1（`TcpConnection.cpp` 的 `HttpContext.h`）
- `http` → `config` 2、`http` → `auth` 1
- `log` → `timer` 3（`TimeStamp.h`）
- `db` → `tcp` 2
- `timer` → `tcp` 2
- `base` → `tcp` 1

`scripts/check_include_direction.py` 按上面的口径解析。目标方向写在脚本的 `ALLOW` 里：`game` 可以依赖 `runtime`，`runtime` 不得新增对 `game` 的依赖，`tcp` 只允许 `base` / `log` / `timer`，`base` 只允许 `log`。`ALLOW` 之外、当前已经存在的头文件在 `GRANDFATHER`。名单内的引用只打印，退出码仍是 0。名单外的新反向边退出码是 1。`tcp` 再 include 其它 `Aoi*.h` 也会失败。`AoiStrip.h` 是唯一留下的例外。

单独写明的头文件：

- `tcp` → `AoiStrip.h`：祖父，目标模块是 `aoi`，需先确认。发送路径仍调用 `RewriteAoiFrameDroppingEntities`，没有改。`tcp` 再包含其它 `Aoi*.h` 会失败。
- `tcp` → `HttpContext.h`：祖父。把 `HttpContext` 从 `TcpConnection` 拿出来尚未执行。
- `base` → `MapInstanceRegistry.h`、`MapLineView.h`：禁止。`/metrics` 仍输出原来的分线指标；过滤规则在 `MapLineView::PrometheusTextForThisProcess()`，`BuildPrometheusMetricsText()` 只拼接调用方传入的文本。`OpsMetrics.h` 仍在祖父名单里。`ProcessEnvConfig.h` 不再被 `base` 包含。
- `GatewayConfigPath.h` 记在 `db` → `game` 和 `runtime` → `game`。`GatewayPushClient.h` 搬到 `game/gateway/` 之后，`runtime/brpc/SessionServiceImpl.cpp`、`runtime/brpc/GameLogicPush.cpp` 和 `runtime/map/MapLineSync.cpp` 仍包含它，分别记在 `runtime` → `game` 和 `map` → `game`。没有新增 include 行。

CI 的 lowlevel 任务在 checkout 之后运行 `python3 scripts/check_include_direction.py`。

`IGameDbRepository` 的声明在 `interfaces/IGameDbRepository.h`。`runtime/IGameDbRepository.h` 只转包含它。类仍在全局命名空间，`luna::db::IGameDbRepository` 是别名。
