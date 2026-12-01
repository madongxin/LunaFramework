# 第二轮整理日志

## baseline/

方向 0。构建、`test_unit.sh`、15 个指定用例、当时存活进程的 `/metrics`、CMake `help`。

## final/

方向 6 结束、写总结之前，用当时的 Debug 二进制又跑了一次那 15 个用例。`*.log` 与 `*.exit` 是这次的输出。去掉时间戳后的 FAIL/OK/PASS 行与 `baseline/` 一致。

`cmake_targets_diff.txt`：逻辑目标 118 个，名称和顺序与方向 0 相同。

`metrics_diff.txt`：没有新的 `/metrics` 抓取，所以没有前后 diff。

## 方向 1–6 的当次输出

这六个方向当时都对照过 `baseline/`，结论写在 `REFACTOR_NOTES.md` 各节。当次的完整 stdout 没有另存。`final/` 不是这六个方向各自的日志，只是全部做完之后的一次。
