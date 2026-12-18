# 新增性能观测指标参考（Metrics Reference）

本轮优化新增的全部 Prometheus 指标均采用无锁原子计数、低基数固定标签（不含玩家 ID/地图 ID），已同步纳入 `test/data/ops_metrics_prometheus_keys.txt` 黄金快照校验。

---

## 一、P0-01：AOI 近远距分层与观察者权威坐标观测（Gateway）

| 指标名 | 类型 | 标签 | 含义与排障用法 |
| :--- | :--- | :--- | :--- |
| `lunaserver_aoi_layer_classify_total` | counter | `result="near\|far\|unknown_viewer\|self"` | AOI V2 分层判定次数分布。正常运行时 `far` 应稳定增长，`unknown_viewer` 应仅在首帧进图前极短窗口出现。 |
| `lunaserver_aoi_viewer_pose_updates_total` | counter | `source="enter_map\|move\|snapshot\|respawn\|leave_map\|route_switch\|self_aoi"` | Gateway 通过服务端权威响应成功刷新观察者坐标的次数分布。 |
| `lunaserver_aoi_viewer_pose_rejected_total` | counter | 无 | 被代次（`generation`）、路由版本（`route_version`）、跨图或旧 `state_seq` 拦截的迟到异步回包数。 |

---

## 二、P0-04：单连接战斗推送水位与补救观测（Gateway）

| 指标名 | 类型 | 标签 | 含义与排障用法 |
| :--- | :--- | :--- | :--- |
| `lunaserver_gateway_combat_drop_move_rescue_total` | counter | 无 | 战斗表现推送写失败时，通过淘汰同连接缓冲中排队旧 MOVE 帧并单次重试成功补救的次数。 |
| `lunaserver_gateway_combat_push_write_fail_total` | counter | 无 | 非可靠战斗表现推送（`batchable`）经单次补救后仍写出失败的次数，与普通 RPC 回包失败解耦。 |

---

## 三、P0-02：MOVE 令牌桶调度与近远层写出间隔观测（Gateway）

| 指标名 | 类型 | 含义与计算公式 |
| :--- | :--- | :--- |
| `lunaserver_aoi_move_pick_age_ms_sum` / `_count` | counter | 实体从首次入槽（`pending_since_ms`）到被 `Pick` 选中的累计等待毫秒与样本数；均值 `sum / count` 反映调度排队年龄。 |
| `lunaserver_aoi_move_budget_wait_ms_sum` / `_count` | counter | 令牌不足触发推迟时精确计算的 `wait_ms` 总和与次数；均值 `sum / count` 应明显低于旧 1000ms 整窗等待。 |
| `lunaserver_aoi_near_write_gap_ms_sum` / `_count` | counter | 近层实体（`layer=1`）两次成功写入内核之间的真实间隔均值（ms）。 |
| `lunaserver_aoi_far_write_gap_ms_sum` / `_count` | counter | 远层实体（`layer=0`）两次成功写入内核之间的真实间隔均值（ms），用于核验远层节流是否生效。 |

---

## 四、P1-02：战斗输出有界异步队列观测（GameLogic）

| 指标名 | 类型 | 含义与排障用法 |
| :--- | :--- | :--- |
| `lunaserver_combat_push_queue_enqueued_total` | counter | 进入 `CombatPushQueue` 的战斗输出批次数。 |
| `lunaserver_combat_push_queue_sent_total` | counter | 已完成 Gateway `PushGrouped` 发送的批次数。 |
| `lunaserver_combat_push_queue_dropped_total` | counter | 队列满时被有界丢弃的**纯非可靠**战斗表现批次数（可靠批次绝不丢弃，正常应为 0）。 |
| `lunaserver_combat_push_queue_depth` | gauge | 当前队列积压批次数，持续升高表示下游 Gateway bRPC 慢于战斗产生速率。 |
| `lunaserver_combat_push_queue_wait_us_total` | counter | 批次在异步队列中的累计排队微秒数；配合 `sent_total` 计算平均排队延迟。 |

---

## 五、P1-04：安全坐标静止跳过观测（GameLogic）

| 指标名 | 类型 | 含义与排障用法 |
| :--- | :--- | :--- |
| `lunaserver_safe_write_stationary_skipped_total` | counter | 非强制保存且相对上次已成功落库位置位移 `<5cm`（同地图模板）而被跳过未标脏写库的次数。 |

---

## 六、P1-06：FirstFPS 压测端 `combat-bots-*.csv` 新增列

在 `LoadTestBot.CombatHeader` 末尾追加 6 列：
- `hotspot_roam_steps`：因连续无目标而主动向历史怪区锚点/出生点中心移动的步数。
- `first_cast_ms`：从进图完成（`InWorld=true`）到首次成功施法（`ReleaseSkillRsp.Ok`）的毫秒数（`-1` 表示全程未施法）。
- `known_alive_monsters`：导出时刻该机器人 `BotPushTracker` 内已知存活怪物数。
- `move_write_gap_mean_ms`：该机器人 `MoveReq` 写出完成平均间隔（ms）。
- `auth_pos_err_mean_m` / `auth_pos_err_peak_m`：该机器人本地预测与服务端权威位置的误差均值与峰值（米）。
