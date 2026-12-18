# scripts/ 索引

只列还在的脚本。引用搜索范围：`CMakeLists.txt`、`scripts/`、`.github/workflows`、`docs/`、根目录 `README.md`、`AGENTS.md`、`deploy/`、`Dockerfile`。

## 启停

| 脚本 | 作用 | 被谁引用 |
|------|------|----------|
| `start_formal.sh` | 正式拓扑常驻启动，默认 `run/formal` | 文档、`run_cluster_local.sh`、`start_cluster.sh`、CI 以外的 runbook |
| `stop_formal.sh` | 按 pid 文件停正式实例，并尽量恢复 config 备份 | `start_formal.sh`、`stop_e2e_cluster.sh`、`run_cluster_local.sh`、runbook |
| `start_cluster.sh` | 设好 formal 环境变量后 `exec start_formal.sh` | `docs/mmo-migration/PHASE3_STATUS.md` |
| `stop_cluster.sh` | 对 `LUNASERVER_RUN_DIR`（默认 `run/formal`）里的 pid 先 TERM 再 KILL | `PHASE3_STATUS.md` |
| `run_cluster_local.sh` | 调 `start_formal.sh`，再在 `run/cluster` 拉起第二套 session（默认 8402） | `PHASE2_STATUS.md`、`docs/mmo-migration/runbooks/ops-basics.md`、`kill_gateway_drill.sh` |
| `run_e2e_cluster.sh` | 高端口 E2E 集群，目录默认 `run/e2e` | runbook、`test_final_e2e.sh`、`run_unity_integration_server.sh` |
| `stop_e2e_cluster.sh` | 把 `LUNASERVER_RUN_DIR` 指到 `run/e2e` 后 `exec stop_formal.sh` | `run_e2e_cluster.sh`、`test_final_e2e.sh`、`stable_gate.sh` |
| `run_unity_integration_server.sh` | 目录改成 `run/unity-e2e` 后 `exec run_e2e_cluster.sh` | `docs/unity-integration-runbook.md`、`docs/client-protocol.md` |
| `stop_unity_integration_server.sh` | 停 Unity 联调那套进程 | 同上，以及 `test_hello_heartbeat.sh` |
| `run_version_local.sh` | 用 29080 一带端口拉起一套进程，跑注册登录冒烟，然后自己停 | `docs/mmo-migration/STATUS.md`、`client/windowstest/README.md` |
| `run_midterm_local.sh` | 单实例 session/gamedb/globalservice/gamelogic/gateway，跑一次 Login 冒烟 | `docs/mmo-distributed-architecture.md`、`STATUS.md`、`docs/mmo-migration/runbooks/kill-drill.md` |

## 构建与依赖

| 脚本 | 作用 | 被谁引用 |
|------|------|----------|
| `build.sh` | CMake 构建入口 | CI、`AGENTS.md`、`README.md`、大量文档 |
| `check_deps.sh` | 检查依赖，不改系统包 | CI、`AGENTS.md`、`ops-basics.md` |
| `install_deps.sh` | 安装依赖，可带 `--build-brpc` | CI、`build.sh`、`Dockerfile`、runbook |
| `gen_proto.sh` | 预览 proto 的 C++ 生成物到构建目录 | 根目录 `README.md` |
| `bootstrap_local_config.sh` | 准备本机配置 | CI、`nightly-stable.yml`、`stable_gate.sh`、runbook |

## 单元与集成测试

| 脚本 | 作用 | 被谁引用 |
|------|------|----------|
| `test.sh` | `unit` 转到 `test_unit.sh`，`integration` 转到 `test_integration.sh`，`lowlevel` 只跑三个不依赖 brpc 的二进制 | CI 和多份进度文档 |
| `test_unit.sh` | 按固定顺序跑单元二进制，失败即停 | `test.sh`、`test_all.sh`、`AGENTS.md` |
| `test_integration.sh` | 需要隔离 Redis/MySQL 的集成用例；未设置专用端口和库名就失败 | `test.sh`、`test_all.sh`、CI |
| `test_isolation_env.sh` | 被集成入口 source，拒绝 `3306`/`6379`/`lunaserver`/`metrics` 和 `lunaserver:dev:` | `test_integration.sh`、`test_migrate_db.sh`、`test_placement.sh`、`test_push_reconnect.sh` |
| `test_all.sh` | 依次跑 `test_reactor.sh`、`test_unit.sh`、`test_integration.sh` | `AGENTS.md`、`README.md`、`PHASE0_STATUS.md`、`PHASE3_STATUS.md` |
| `test_reactor.sh` | Reactor / ProtoFraming | CI、`test_all.sh` |
| `test_sanitizers.sh` | ASan/TSan 构建和测试，TSan 抑制文件是 `tools/tsan_suppressions.txt` | CI、`stable_gate.sh` |
| `test_placement.sh` | Placement，依赖 Redis | `test_integration.sh`、`PHASE2_STATUS.md` |
| `test_migrate_db.sh` | 迁移脚本往返 | CI、`test_integration.sh` |
| `test_unity_contract.sh` | Unity 契约 | `client_ready_gate.sh`、联调文档 |
| `test_unity_two_clients.sh` | 双客户端契约 | `unity-contract.yml` |
| `check_luna_protocol_contract.sh` | 跨仓库协议检查；没设 `LUNA_REPO` 时不阻塞 `test_unit.sh` | `test_unit.sh`、`unity-contract.yml` |
| `check_public_protocol.sh` | 公网协议策略 | CI、`docs/protocol/public-protocol-policy.md` |
| `client_ready_gate.sh` | 客户端可联调的一组检查 | CI、`stable_gate.sh` |
| `stable_gate.sh` | 稳定门禁，串起若干演练和冒烟 | `nightly-stable.yml`、进度文档 |

## 故障演练

| 脚本 | 作用 | 被谁引用 |
|------|------|----------|
| `chaos_kill.sh` | 调 `kill_logic_and_recover.sh` | `PHASE3_STATUS.md` |
| `kill_logic_and_recover.sh` | 杀掉 logic 再恢复 | `chaos_kill.sh`、`PHASE2_STATUS.md` |
| `kill_logic_drill.sh` | logic 故障演练 | runbook、`test_logic_auto_recovery.sh` |
| `kill_gateway_drill.sh` | gateway 故障演练 | `docs/runbook/gateway-failure.md` |
| `kill_session_drill.sh` | session 故障演练 | `ops-basics.md` |
| `kill_gamedb_drill.sh` | gamedb 故障演练 | `ops-basics.md` |
| `network_partition_drill.sh` | 网络分区 | `ops-basics.md`、进度文档 |
| `test_session_failover.sh` | session 切换 | `stable_gate.sh`、`docs/runbook/session-failure.md` |
| `test_session_ha.sh` | session 高可用 | `kill_session_drill.sh` |
| `test_logic_auto_recovery.sh` | logic 自动恢复 | `stable_gate.sh`、`docs/runbook/logic-recovery.md` |
| `test_logic_player_recovery.sh` | 玩家恢复 | `test_final_e2e.sh` |
| `test_gamedb_unknown_result_failover.sh` | gamedb 未知结果切换 | `stable_gate.sh`、`docs/runbook/gamedb-failure.md` |
| `test_registry_outage.sh` | 注册中心中断 | `stable_gate.sh` |
| `test_dual_gw_e2e.sh` | 双 gateway | runbook、进度文档 |
| `test_discovery.sh` | 服务发现 | `PHASE2_STATUS.md` |
| `test_dynamic_logic_scale.sh` | logic 扩缩 | `stable_gate.sh`、`test_final_e2e.sh` |

## 压测与采样

| 脚本 | 作用 | 被谁引用 |
|------|------|----------|
| `load_test.sh` | 登录压测入口 | `load_game_login_stress.sh`、压测文档 |
| `load_game_login_stress.sh` | 登录突发 | `docs/login_burst_capacity_report.md` 等 |
| `load_tcp_baseline.sh` | TCP 基线 | `stable_gate.sh`、稳定版说明 |
| `soak_test.sh` | 长时间浸泡 | `stable_gate.sh`、`test_final_e2e.sh` |
| `egress_sampler.sh` | 出口采样 | `egress_report.py`、`docs/perf_audit/stalled_conn_investigation.md` |
| `capture_baseline.sh` | 把 `/metrics` 写到 `docs/mmo-migration/baselines/` | `docs/mmo-migration/BASELINE.md` |
| `dump_parked_sockets.sh` | 导出停驻连接 | `start_formal.sh`、停滞连接调查 |
| `protect_ssh_egress.sh` | 给 SSH 留出口带宽 | `docs/perf_audit/egress_budget_audit.md` |

## 导出与发布

| 脚本 | 作用 | 被谁引用 |
|------|------|----------|
| `export_unity_protocol.sh` | 导出 Unity 协议和 descriptor | CI、`test_unit.sh`、协议文档 |
| `export_release_bundle.sh` | 打发布包 | `stable_gate.sh` |
| `sync_prometheus_sd.sh` | 同步 Prometheus 服务发现 | `deploy/prometheus/scrape-lunaserver.yml`、`start_formal.sh` |

## 数据库迁移

| 脚本 | 作用 | 被谁引用 |
|------|------|----------|
| `migrate_db.sh` | 执行迁移 | CI、`start_formal.sh`、`test_integration.sh` |
| `rollback_db.sh` | 回滚迁移 | `test_migrate_db.sh`、好友验收文档 |
| `redis_clear_runtime.sh` | 清运行时 Redis 键 | `start_formal.sh`、`stop_formal.sh` |

## 一次性或调试

| 脚本 | 作用 | 被谁引用 |
|------|------|----------|
| `smoke.sh` | 对一个 HTTP 口查 `/api/liveness` 和 `/api/version` | `PHASE3_STATUS.md` |
| `smoke_test.sh` | 对正式拓扑多个口核对 `service` 字段 | `deploy/compose.cluster.yml`、`ops-basics.md` |
| `test_final_e2e.sh` | 编排最终 E2E；`--start-cluster` 会先起 `run_e2e_cluster.sh` | `test_e2e_20x.sh` |
| `test_e2e_20x.sh` | 把最终 E2E 重复跑 | `stable_gate.sh` |
| `e2e_inventory.sh` | 被多个 E2E 脚本 source，查端口和 pid | 多个 `test_*e2e*`、`kill_*` |
| `run_version.sh` | 对照 HEAD、配置 SHA 和各二进制的版本标记，不启动进程 | `AGENTS.md`、`PHASE0_STATUS.md`、`PHASE1_STATUS.md` |
| `test_hello_heartbeat.sh` | 心跳 | `client_ready_gate.sh` |
| `test_map_capacity.sh` | 地图容量 | `client_ready_gate.sh` |
| `test_player_mail_e2e.sh` | 邮件联调 | `client_ready_gate.sh` |
| `test_two_player_aoi.sh` | 双人 AOI | `client_ready_gate.sh` |
| `test_world_snapshot.sh` | 世界快照 | `client_ready_gate.sh` |
| `test_push_reconnect.sh` | 推送重连 | `test_integration.sh` |
| `test_duplicate_login_e2e.sh` | 重复登录，唯一调用 `duplicate-login` 的脚本 | 无 |
| `test_s3_social.sh` | 社交验收 | `docs/release/unity-integration-s3.md`、`client_ready_gate.sh` |
| `test_channel_snapshot_race.sh` | 频道快照竞态 | `stable_gate.sh` |

## 非脚本文件

| 文件 | 作用 | 被谁引用 |
|------|------|----------|
| `aoi_reconcile.py` | AOI 对账 | `docs/perf_audit/stalled_conn_investigation.md`，以及未跟踪的 `run/formal/aoi_retest_20261113_1059.md` |
| `egress_report.py` | 读 `egress_sampler.sh` 的采样 | `egress_sampler.sh`、停滞连接调查 |
| `loadtest_summary.py` | 按时间窗汇总 Prometheus 指标，缺失就打印「缺失」 | `docs/archive/data/loadtest605/before_after_metrics.md` |
| `mail_claim_reconcile.sql` | 邮件领取对账 SQL | `docs/mail_claim_receipt_contract.md`、`docs/mail_claim_e2e_runbook.md` |
| `dump_client_side.md` | 客户端侧导出说明 | `docs/perf_audit/stalled_conn_investigation.md` |
| `path_topology_check.md` | 路径拓扑检查说明 | 同上 |

## 成对脚本的区别

读的是脚本正文，不是文件名。

- `start_formal.sh` 自己拉起 2 gateway、2 gamelogic、2 gamedb、1 globalservice、2 session，目录默认 `run/formal`，并设置出口、外推、登录并发等默认环境变量。
- `start_cluster.sh` 先把 `LUNASERVER_FORMAL`、`LUNASERVER_ADVERTISE_HOST`、`LUNASERVER_HTTP_BIND`、`LUNASERVER_ENABLE_ADMIN` 设上默认值，然后 `exec start_formal.sh`。它不另写启动循环。
- `run_cluster_local.sh` 调用 `start_formal.sh`，目录默认 `run/cluster`，然后再单独 nohup 一个 `sess-1`（HTTP 默认 8096，游戏口默认 8402）。注释写 gateway 的 `session_addrs` 含双 Session。
- `stop_formal.sh` 读 pid 文件发 TERM，一秒后仍在的发 KILL，并尽量恢复 config 备份。
- `stop_cluster.sh` 也按 pid 文件停，但等待循环最多约 10 秒，默认目录同样是 `run/formal`。它不恢复 config 备份。
- `run_version.sh` 只读检查本地构建目录。默认使用 `build`，可用 `LUNASERVER_BUILD_DIR` 指定其他目录。
  `revision` 比较当前 HEAD 和配置阶段的 SHA，`tracked` 单列已跟踪文件的变化，不含未跟踪文件。
  `configured_sha=present` 表示该文件含配置时的 SHA 字符串。它不能证明构建时工作区干净，也不能代表正在运行的版本。
  先测试再提交会暂时出现 `different`。发布前在最终提交上重新构建、验证并复查。
- `run_version_local.sh` 用 29080 一段端口自己起停一套多开进程，并跑注册登录。
- `run_midterm_local.sh` 用另一段端口起单份 session、gamedb、globalservice、gamelogic、gateway，只做 Login 冒烟。两套冒烟的端口表不一样，进程数量也不一样。
- `run_e2e_cluster.sh` 用 19080 一段端口，目录 `run/e2e`，实验开关默认关。`stop_e2e_cluster.sh` 把目录指到 `run/e2e` 后转给 `stop_formal.sh`。
- `smoke.sh` 只查一个 HTTP 口的 `/api/liveness` 和 `/api/version`，默认 8080。
- `smoke_test.sh` 查 gateway、gamelogic、globalservice、session、gamedb 多个口，并核对 JSON 里的 `service` 字段和 `/health/live`。
- `test.sh` 是分发器：`unit`、`integration`、`lowlevel` 三选一。`unit` 直接转到 `test_unit.sh`。
- `test_all.sh` 固定串行 `test_reactor.sh`、`test_unit.sh`、`test_integration.sh`，没有 `lowlevel` 分支。
- `test_final_e2e.sh` 才是场景编排：检查 `game_tcp_e2e_client`，可选 `--start-cluster`，并按 `SCENARIOS` 跑场景。

### 压测机器人扩圈寻怪

FirstFPS 压测端默认关闭。启动前设置 LUNA_LOADTEST_EXPAND_HUNT=1 后，连续五步无目标才将已知存活怪物的搜索半径从 110 扩到 165，施法距离不变。
用 combat_coverage.py 的 --bots 读取 combat-bots CSV。bot_funnel.expanded_hunt 统计已绑定机器人的累计扩圈步数、命中步数和人数。旧表缺字段返回 null。命中只表示找到常规范围外的目标，同一只怪可重复计数。最终仍需比较同等时长下的服务端施法成功人数。

### 位置更新与出口复测

- 在相同人数、同一地图、同一时长下采集两台 Gateway 和两台 GameLogic 的 /metrics，按进程做差后再求和。实例重启或计数回退时另选窗口。对比时同时列出移动请求数、技能成功数和在线人数。
- 用相同时间点的 tc -s qdisc show dev eth0 文本与两台 Gateway 快照运行 python3 -B scripts/egress_scenarios.py --seconds 180 --pair gw0.start gw0.end --pair gw1.start gw1.end --qdisc tc.start tc.end。只读取 parent 1:10 的子队列，单台主机只传一次。move_reply_ok_upper_mbps 假定每帧都可节省顶层 ok 的 4 字节。residual_bytes_per_frame 包含重传、合包和跨窗口排队，不能直接拿来调预算。
- GameLogic 速度计数 lunaserver_aoi_velocity_*_total 仅覆盖触发速度变化且当前移动的事件。起步、明显变速、大转向、受保护的小转向和候选依次分类，停车仍看原 arrival_stop。候选要求距离至少 16 米、间隔小于 150ms、误差至多 10cm、转角至多 3 度、速度向量差至多 0.25m/s、速率差至多 0.05m/s，同时排除关键帧和漂移。候选数不代表可节约的出口帧数。
- Gateway 的 lunaserver_aoi_near_budget_wait_total 只在无名额时计数。near_slot_wait 和 near_picked 对应有名额时落选和入选的近距实体。只计等待至少 500ms 的实体，每轮选人都可能重复计数。旧 capped 指标包含账本中的非候选实体，不能等同于丢包。
- 对 lunaserver_grouped_push_ns_total 和 samples_total 按 path、stage 分别计算增量之比。route 每组一次，build、rpc、result 按目标 Gateway。publisher 表示需要逐人回写的发布器，combat 表示 combat. 消息。rpc 含客户端调用内部序列化。玩家队列用 lunaserver_dispatch_overlap_us_total 和 overlap_samples_total 观察等待超 20ms 且与紧邻前序任务有正重叠的样本。同一段执行可与多个等待区间重叠，不能汇总为 CPU 时间。
- 单测 map_runtime_aoi_test 对同一组 96 个 MOVE 枚举合并与提前唤醒的四种组合。combat_skill_flow_test 用两个 Gateway、九组事件和一道可靠边界比较聚合前后顺序与请求组数。合成输入不代表线上收益。线上消融需要各开关独立部署，其他参数保持不变。
- python3 -B scripts/movement_observations.py --movement movement.json --stalls trace.jsonl 支持单独指定其一。可用 --trace-window 10 190 仅过滤 Unity 停滞记录的 t 字段，区间左闭右开。移动汇总仍为导出全程。报告中的 XZ 距离是停滞样本的模型与最近权威点间距，不可推断所有玩家的外推误差。
- python3 -B scripts/log_capacity.py --keep 3 --days 7 --warn 85 --sample-seconds 30 只估算归档候选、各前缀体积和距水位的空间差。候选按逻辑字节计算，实际可释放空间受稀疏文件和打开句柄影响。增长倒计时假设当前净增速恒定，不含其他写入。返回 1 表示达到水位，不执行清理。

### 三个移动实验（进程启动时独立设置，默认关闭）

| 变量 | 进程 | 仅设置为 1 时的行为 |
|---|---|---|
| LUNASERVER_AOI_FAR_TURN | GameLogic | 仅对上述候选、且处于配置近层半径以外的实体跳过本次 MOVE。沿用上次发送的速度、时间基准，观察 aoi_velocity_deferred_total；不额外启动补发定时器 |
| LUNASERVER_AOI_NEAR_PRIORITY | Gateway | 在已有近层名额中，让已等待至少 500ms 的普通近距实体优先。保留硬静默、远层借位、原有字节上限和可靠消息处理 |
| LUNASERVER_MOVE_COMPACT_REPLY | GameLogic | 仅省略成功 MOVE 的顶层 ok 文本，保留双层成功标志、位置、序号、时间、追踪字段和错误详情。客户端应检查成功标志 |

逐项开启并与全关基线比较，保持人数、地图、时间、怪物 Buff 过滤、原有 AOI 队列开关和带宽一致。同步记录近远层静默、校正距离、发送与超时、队列丢包及重传。回退时移除对应变量或设为 0 后重启相应进程。
