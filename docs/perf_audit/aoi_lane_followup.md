# AOI 发布与写入复测

## 对照方式

使用相同地图、机器人名单和战斗时长，每轮预热后记录各进程相同起止点的 /metrics。先在每个进程内做差再按角色相加，遇到重启或计数回退就重采。先固定怪物 Buff 范围过滤及原有带宽策略，机器人扩圈和战斗聚合单独测。

- LUNASERVER_AOI_INGRESS_MERGE 和 LUNASERVER_AOI_EARLY_DRAIN 默认开启。分别设 0 回退。双关、仅入队合并、两项都开三轮，比较丢弃、排队和推送时间。阈值 48 针对单个 lane，64 是纯 MOVE 淘汰上限，可靠批可暂时超出。
- LUNASERVER_COMBAT_BATCH_PUSH=1 才启用普通战斗推送聚合。单次输出内，合并后最多 64 项、65536 字节负载。单个超大事件原样发送。击杀、预警和怪物 AOI 分开。比较 grouped push 调用数、失败率和战斗耗时，关注一次失败影响更多收件人的风险。
- LUNA_LOADTEST_EXPAND_HUNT=1 仅用于 FirstFPS 压测进程。客户端覆盖率与服务端施法人数分别报告。
- 开关在进程启动前设置，切换实验需要新进程。线上停服操作须单独授权。

## AOI 指标

GameLogic 的 lunaserver_aoi_publish_ 前缀下，以下计数都以 _total 结尾。使用窗口增量，分母为零时不出比值。

| 问题 | 计算 |
|---|---|
| 合并发生在哪里 | merged / move_input 为入队合并比例，sampled_out 为发布抽样数。hold 释放重新入队会重复计入输入 |
| 是否真的丢弃 | 单独看 lunaserver_aoi_move_shed_total，suppressed 则包含收件人门禁拦截的各种事件 |
| 是否提前出队 | pressure / drains 为截止时间前达到阈值的纯 MOVE 出队占比 |
| 等得久还是发得慢 | oldest_ms / drains 为每次出队最老批的平均年龄。worker_us / drains 包含分组推送，push_us / push_calls 为单次分组调用均值，均不能推断 P99 |

## MOVE 回包评估

两网关窗口用 python3 -B scripts/egress_scenarios.py --seconds 180 --pair gw0.start gw0.end --pair gw1.start gw1.end。accf3d8 的一次 200 机器人样本中，move 有 79478 帧、16337638 字节，move_reply 有 186465 帧、14152894 字节，占已准入帧字节 42.25% 和 36.60%。若后者每帧压缩 8 字节，理论节省 186465 × 8 × 8 / 180 / 10^6 ≈ 0.0663 Mbps。未计重传、实际分段及拒绝帧。MoveRsp 携带权威位置、朝向、序号和服务端时间。本轮不删字段、不降确认频率。

## 安全位置与 MySQL

按 lunaserver_safe_write_ 前缀和 _total 后缀取增量。

1. GameLogic 的 throttle、force、logout、leave、other 统计进入保存调用的来源。force 包含持有地图快照的强制刷写，不能用它反推独立停服次数。与 lunaserver_safe_pos_deferred_total 对比，任务可能跳过或补写。
2. ok、skipped、failed 是调用方观察到的结果。超时不能证明数据库未写入。GameDB 的 sql_ok 和 sql_failed 统计 player_last_safe_position 的 UPSERT 返回结果，包含不同进程收到的重复尝试。不要把这些值解释为磁盘 IOPS 或持久化保证。
3. 已启用 Performance Schema 且有只读权限时，在相同窗口两端执行下列查询。对每张业务表分别做差，按增量排序。表处理器操作与 UPSERT 语句数不会一一相等。计数清零、未启用采集或表消失时不可比较。

```sql
SELECT OBJECT_NAME, COUNT_INSERT, COUNT_UPDATE, COUNT_DELETE
FROM performance_schema.table_io_waits_summary_by_table
WHERE OBJECT_SCHEMA = DATABASE();
```
