# 模块 include 方向

口径：在 `apps/` `base/` `db/` `game/` `http/` `log/` `redis/` `runtime/` `tcp/` `timer/` 里，按文件名把 `#include "..."` 归到这些目录。跳过 `*.pb.*`。同一目录内的引用不算。数字是这次扫描的结果。

主要边：

- `game` → `runtime` 310
- `runtime` → `game` 73
- `game` → `db` 70
- `db` → `runtime` 18
- `db` → `game` 4（`MailStore.h`、`MailTypes.h`、`game.pb.h`、`SessionStore.h`）
- `tcp` → `runtime` 5（`TcpConnection` 引用 `MoveSendConfig.h`、`ParkProbe.h`、`AoiStrip.h`、`NetIoEnvConfig.h`、`SendBufV2.h`）
- `base` → `runtime` 4（都在 `base/PrometheusMetrics.cpp`：`OpsMetrics.h`、`MapInstanceRegistry.h`、`MapLineView.h`、`ProcessEnvConfig.h`）
- `runtime` → `tcp` 4
- `tcp` → `game` 0

`scripts/check_include_direction.py` 用一份「当前已经存在的边」当允许列表，只打印名单之外的新边，退出码始终是 0。它不进 CI。

`IGameDbRepository` 的声明在 `interfaces/IGameDbRepository.h`。`runtime/IGameDbRepository.h` 只转包含它。类仍在全局命名空间，`luna::db::IGameDbRepository` 是别名。
