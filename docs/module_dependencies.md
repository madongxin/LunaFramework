# 模块 include 方向

口径：在 `apps/` `base/` `db/` `game/` `http/` `interfaces/` `log/` `redis/` `runtime/` `tcp/` `timer/` 里，按被包含文件的 basename 把 `#include "..."` 归到这些目录。`runtime/aoi`、`runtime/map`、`runtime/health` 单独成模块。跳过作为源文件的 `*.pb.cc` / `*.pb.h`。作为目标的 `*.pb.h` 计入。同一模块内的引用不算。源码树里找不到的头文件（构建目录里的 Lua 嵌入头、第三方、`rocksdb/`）不计入，也不导致失败。

`IGameDbRepository.h` 同时在 `interfaces/` 和 `runtime/`。`LUNASERVER_BASE_INCLUDES` 含 `runtime/`、不含 `interfaces/`，所以这个 basename 记到 `runtime` 转接头。转接头去掉、include 路径改到 `interfaces/` 之后，再改成记到 `interfaces`。

`runtime/aoi/`、`runtime/map/`、`runtime/health/` 按子目录识别成 `aoi`、`map`、`health`。`runtime/brpc/` 和 `runtime/discovery/` 仍算 `runtime`。Gateway 登录 C++ 在 `game/gateway/`，`game/lua/gateway/` 仍在原处。

数字是这次扫描的结果。原先 `game` → `runtime` 335 拆成 `game` → `runtime` 234、`game` → `aoi` 39、`game` → `map` 53、`game` → `health` 9。原先 `runtime` → `game` 54 拆成 `runtime` → `game` 40、`aoi` → `game` 4、`map` → `game` 7、`health` → `game` 3。

- `game` → `db` 70
- `game` → `base` 52
- `game` → `log` 37
- `game` → `redis` 18
- `game` → `tcp` 14
- `db` → `runtime` 17
- `db` → `game` 5（`MailStore.h`、`MailTypes.h`、`game.pb.h`、`SessionStore.h`、`GatewayConfigPath.h`）
- `tcp` → `runtime` 4（`TcpConnection`：`SendBufV2.h`、`MoveSendConfig.h`、`ParkProbe.h`、`NetIoEnvConfig.h`）
- `tcp` → `aoi` 1（`AoiStrip.h`）
- `base` → `runtime` 1（`base/PrometheusMetrics.cpp` 的 `OpsMetrics.h`）
- `runtime` → `tcp` 4
- `tcp` → `http` 1（`TcpConnection.cpp` 的 `HttpContext.h`）
- `http` → `runtime` 3
- `log` → `timer` 3（`TimeStamp.h`）
- `db` → `tcp` 2
- `timer` → `tcp` 2
- `base` → `tcp` 1

`scripts/check_include_direction.py` 按上面的口径解析。目标方向写在脚本的 `ALLOW` 里：`game` 可以依赖 `runtime`，`runtime` 不得新增对 `game` 的依赖，`tcp` 只允许 `base` / `log` / `timer`，`base` 只允许 `log`。`ALLOW` 之外、当前已经存在的头文件在 `GRANDFATHER`。名单内的引用只打印，退出码仍是 0。名单外的新反向边退出码是 1。`tcp` 再 include 其它 `Aoi*.h` 也会失败。`AoiStrip.h` 是唯一留下的例外。

单独写明的头文件：

- `tcp` → `AoiStrip.h`：祖父，目标模块是 `aoi`，需先确认。发送路径仍调用 `RewriteAoiFrameDroppingEntities`，没有改。`tcp` 再包含其它 `Aoi*.h` 会失败。
- `tcp` → `HttpContext.h`：祖父。把 `HttpContext` 从 `TcpConnection` 拿出来尚未执行。
- `base` → `MapInstanceRegistry.h`、`MapLineView.h`：禁止。`/metrics` 仍输出原来的分线指标；过滤规则在 `MapLineView::PrometheusTextForThisProcess()`，`BuildPrometheusMetricsText()` 只拼接调用方传入的文本。`OpsMetrics.h` 仍在祖父名单里。`ProcessEnvConfig.h` 不再被 `base` 包含。
- `GatewayConfigPath.h` 从 `db` → `runtime` 改记为 `db` → `game`。`runtime/health/HealthProbe.cpp` 包含 `GatewayAuthClients.h`，记在 `health` → `game`。`runtime/brpc/SessionRpcClient.cpp` 仍包含 `GatewayConfigPath.h`，记在 `runtime` → `game`。没有新增 include 行。

CI 的 lowlevel 任务在 checkout 之后运行 `python3 scripts/check_include_direction.py`。

`IGameDbRepository` 的声明在 `interfaces/IGameDbRepository.h`。`runtime/IGameDbRepository.h` 只转包含它。类仍在全局命名空间，`luna::db::IGameDbRepository` 是别名。
