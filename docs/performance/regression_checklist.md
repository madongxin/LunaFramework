# 回归验证与上线前检查清单（Regression Checklist）

## 一、构建与静态门禁（已全部通过）
- [x] `python3 scripts/check_include_direction.py` 输出 `new_disallowed_includes 0`
- [x] `LUNASERVER_JOBS=1 ./scripts/build.sh Debug` 串行构建 `exit 0`（无 OOM、无并行构建）
- [x] `./scripts/test_unit.sh` 输出 `test_unit.sh PASS`
- [x] `ops_metrics_golden_test` 黄金指标快照与导出键完全匹配
- [x] `git diff --check` 无空白/尾空格/冲突标记错误
- [x] 远程 9 进程正式集群未受构建影响，仍正常运行原基线 `a31add5`
- [x] FirstFPS `dotnet build Luna.Runtime.csproj` 编译通过（0 errors），且仅修改 `Assets/Luna/Runtime/LoadTest/`

## 二、获批重启正式集群前检查项
- [ ] 人工确认磁盘清理方案（建议先清理 `/root/project/linuxp.zip` 与过期日志，使 `/` 使用率 `< 75%`）
- [ ] 确认保持现有 C 组环境变量不新增实验开关：
  - `LUNASERVER_FORMAL=1`
  - `LUNASERVER_AOI_V2_LAYERS=1`
  - `LUNASERVER_EGRESS_ENFORCE=1`
  - `LUNASERVER_AOI_INGRESS_MERGE=1`
  - `LUNASERVER_AOI_EARLY_DRAIN=1`
  - `LUNASERVER_MONSTER_BUFF_SCOPE=1`
- [ ] 使用 `./scripts/stop_formal.sh` 与 `./scripts/start_formal.sh` 重启后核验 9 个 `/api/version` 端口均返回新 HEAD SHA，且 `/healthz` / `/readyz` 正常

## 三、重启后单客户端功能冒烟核验
- [ ] 登录 → 进图 → 移动 → 攻击怪物 → 击杀掉落 → 死亡自动复活 → 切线/传送门 → 断线重连 → 登出全链路正常
- [ ] Gateway `/metrics` 确认 `lunaserver_aoi_viewer_pose_updates_total{source="enter_map"} > 0` 与 `source="move" > 0`
- [ ] GameLogic `/metrics` 确认 `lunaserver_combat_push_queue_enqueued_total == sent_total` 且 `dropped_total == 0`
- [ ] MySQL 确认 `player_last_safe_position.position_version` 随正常移动保存单调递增（`1 -> 2 -> 3 ...`）

## 四、下一轮 200 机器人压测验收核对项（对比 C 组基线）
- [ ] **P0-01**：`lunaserver_aoi_layer_classify_total{result="far"} > 0`，远层静默 P99 有效采样恢复至 `> 0`（目标 `38/38`）
- [ ] **P0-02**：`近距待发 P99` 较基线 `828ms` 明显下降（目标 `< 300ms`），`lunaserver_aoi_move_budget_wait_ms_sum / count < 400ms`
- [ ] **P0-03**：游戏出口平均带宽、队列丢包率（基线 `1.699%`）与 TCP 重传比例（基线 `0.713%`）明显下降
- [ ] **P0-04**：`lunaserver_gateway_combat_push_write_fail_total == 0`、`lunaserver_socket_refused_total{reason="normal_cap"} == 0`
- [ ] **P1-01/02**：`玩家串行等待 >20ms 比例` 较基线 `3.293%` 大幅下降（目标 `< 0.5%`），`combat_stage_us{stage="request"}` 均耗时由 ~4.1ms 显著下降，`push_queue_dropped_total == 0`
- [ ] **P1-03**：`AOI 最老批平均年龄` 较基线 `50.84ms` 降至 `< 30ms`
- [ ] **P1-04**：安全坐标 `sql_ok` 维持正常落库同时 MySQL IOPS / `io_wait` 下降，`stationary_skipped` 对静止角色生效
- [ ] **P1-06**：200 机器人成功施法覆盖率较基线 `~75%` 提升至 `≥ 95%`
- [ ] **系统稳定性**：`TCP 断开 == 0`，`UNKNOWN_RESULT == 0`，整机 CPU `< 50%`，可用内存健康
