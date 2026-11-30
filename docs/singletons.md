# 单例

## 口径

在 `apps/` `base/` `db/` `game/` `http/` `log/` `redis/` `runtime/` `tcp/` `timer/` 里搜索 `::Instance(`，跳过 `*.pb.*`、`test/`、`docs/`、`.deps/`。

- 调用：1387 处，110 个文件。
- 定义形态 `&Type::Instance()`：84 处。

提示里的「约 62 个定义、约 1373 次调用」和这次不是同一把尺子。1373 接近这次的调用数。

## 没有拆

`OpsMetrics` 没有从 `Instance()` 上摘下来。阶段 0 没有覆盖它各个方法的表征测试，按「没有测试保护就不做结构性改动」停在文档。

`RedisPool` 被正式启动和一批 integration 用例使用，不作为第二个拆除对象。

## 初始化

不改现有 `Instance()` 的构造顺序。`g_main_loop` 仍是信号处理器能看见的原始指针，不收进会析构的对象。
