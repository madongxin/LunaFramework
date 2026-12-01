# scripts/ 索引

只列清单。本轮没有删脚本，没有改脚本内容、文件名或可执行位。引用搜索范围：`CMakeLists.txt`、`scripts/`、`.github/workflows`、`docs/`、根目录 `README.md`、`AGENTS.md`、`deploy/`、`Dockerfile`。仓库里还有一份未跟踪的 `docs/LunaServer_Server_Cursor_Foundation_Prompt (1).md`，下面提到它时会写明。

## 启停

| 脚本 | 作用 | 被谁引用 |
|------|------|----------|
| `start_formal.sh` | 正式拓扑常驻启动，默认 `run/formal` | 文档、`run_cluster_local.sh`、`start_cluster.sh`、`run_local.sh`、CI 以外的 runbook |
| `stop_formal.sh` | 按 pid 文件停正式实例，并尽量恢复 config 备份 | `start_formal.sh`、`stop_e2e_cluster.sh`、`run_cluster_local.sh`、`stop_local.sh`、runbook |
| `start_cluster.sh` | 设好 formal 环境变量后 `exec start_formal.sh` | `docs/mmo-migration/PHASE3_STATUS.md` |
| `stop_cluster.sh` | 对 `LUNASERVER_RUN_DIR`（默认 `run/formal`）里的 pid 先 TERM 再 KILL | `PHASE3_STATUS.md`、`stop_cluster_local.sh` |
| `run_cluster_local.sh` | 调 `start_formal.sh`，再在 `run/cluster` 拉起第二套 session（默认 8402） | `PHASE2_STATUS.md`、`docs/mmo-migration/runbooks/ops-basics.md`、`kill_gateway_drill.sh` |
| `stop_cluster_local.sh` | 先停 `run/cluster` 或 `run/formal` 的 pid；参数也可走 `docker compose -f compose.yml down` | `docs/archive/progress/distributed_remediation_progress.md` |
| `run_local.sh` | `exec start_formal.sh` | 无 |
| `stop_local.sh` | `exec stop_formal.sh` | `start_formal.sh` |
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
| `check_deps.sh` | 检查依赖，不改系统包 | CI、`AGENTS.md`、`bootstrap.sh` |
| `install_deps.sh` | 安装依赖，可带 `--build-brpc` | CI、`build.sh`、`Dockerfile`、runbook |
| `gen_proto.sh` | 预览 proto 的 C++ 生成物到构建目录 | 根目录 `README.md` |
| `bootstrap.sh` | `exec check_deps.sh` | `PHASE3_STATUS.md`、`ops-basics.md` |
| `bootstrap_local_config.sh` | 准备本机配置 | CI、`nightly-stable.yml`、`stable_gate.sh`、runbook |
| `refresh_ide.sh`、`refresh_ide.ps1` | 刷新 IDE 编译数据库 | 只在 `REFACTOR_NOTES.md` 里被点名 |

## 单元与集成测试

| 脚本 | 作用 | 被谁引用 |
|------|------|----------|
| `test.sh` | `unit` 转到 `test_unit.sh`，`integration` 转到 `test_integration.sh`，`lowlevel` 只跑三个不依赖 brpc 的二进制 | CI 和多份进度文档 |
| `test_unit.sh` | 按固定顺序跑单元二进制，失败即停 | `test.sh`、`test_all.sh`、`AGENTS.md` |
| `test_integration.sh` | 需要 Redis/MySQL 的集成用例 | `test.sh`、`test_all.sh`、CI |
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
| `test_gateway_active_reconnect.sh` | 杀掉 gw0 后从 gw1 重连 | 无 |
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
| `docker_image_from_build.sh` | 用已编好的二进制做镜像 | `docs/archive/progress/distributed_remediation_progress.md` |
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
| `final_e2e.sh` | `exec test_final_e2e.sh` | 进度文档、`test_final_e2e.sh`、`test_e2e_20x.sh` |
| `test_final_e2e.sh` | 编排最终 E2E；`--start-cluster` 会先起 `run_e2e_cluster.sh` | `final_e2e.sh`、`test_e2e_20x.sh` |
| `test_e2e_20x.sh` | 把最终 E2E 重复跑 | `stable_gate.sh` |
| `e2e_inventory.sh` | 被多个 E2E 脚本 source，查端口和 pid | 多个 `test_*e2e*`、`kill_*` |
| `run_version.sh` | 只打印 git sha、构建类型和二进制是否存在，不启动进程 | `AGENTS.md`、`PHASE0_STATUS.md`、`PHASE1_STATUS.md` |
| `test_hello_heartbeat.sh` | 心跳 | `client_ready_gate.sh` |
| `test_map_capacity.sh` | 地图容量 | `client_ready_gate.sh` |
| `test_player_mail_e2e.sh` | 邮件联调 | `client_ready_gate.sh` |
| `test_two_player_aoi.sh` | 双人 AOI | `client_ready_gate.sh` |
| `test_world_snapshot.sh` | 世界快照 | `client_ready_gate.sh` |
| `test_push_reconnect.sh` | 推送重连 | `test_integration.sh` |
| `test_duplicate_login_e2e.sh` | 重复登录 | 只在未跟踪的 Foundation Prompt 副本里出现 |
| `test_s3_social.sh` | 社交验收 | `docs/release/unity-integration-s3.md`、`client_ready_gate.sh` |
| `test_channel_snapshot_race.sh` | 频道快照竞态 | `stable_gate.sh` |

## 非脚本文件

| 文件 | 作用 | 被谁引用 |
|------|------|----------|
| `aoi_reconcile.py` | AOI 对账 | `docs/perf_audit/stalled_conn_investigation.md`，以及未跟踪的 `run/formal/aoi_retest_20261113_1059.md` |
| `egress_report.py` | 读 `egress_sampler.sh` 的采样 | `egress_sampler.sh`、停滞连接调查 |
| `loadtest_summary.py` | 按时间窗汇总 Prometheus 指标，缺失就打印「缺失」 | 无 |
| `mail_claim_reconcile.sql` | 邮件领取对账 SQL | `docs/mail_claim_receipt_contract.md`、`docs/mail_claim_e2e_runbook.md` |
| `dump_client_side.md` | 客户端侧导出说明 | `docs/perf_audit/stalled_conn_investigation.md` |
| `path_topology_check.md` | 路径拓扑检查说明 | 同上 |

## 没有任何引用

下面三个文件名在上述范围内没有出现（脚本自己除外）。只列清单，不删除。

| 文件 | 从文件头读到的用途 |
|------|-------------------|
| `run_local.sh` | `exec start_formal.sh`，注释写「本地正式启动别名」 |
| `test_gateway_active_reconnect.sh` | 注释写：同一活动 Session 在 SIGKILL gw0 后经 gw1 Reconnect |
| `loadtest_summary.py` | 注释写：压测窗口汇总，缺指标打印「缺失」 |

`refresh_ide.sh` / `refresh_ide.ps1` 只在 `REFACTOR_NOTES.md` 被提到，没有被构建或 CI 调用。`test_duplicate_login_e2e.sh` 只出现在未跟踪的提示词副本里。

## 成对脚本的区别

读的是脚本正文，不是文件名。

- `start_formal.sh` 自己拉起 2 gateway、2 gamelogic、2 gamedb、1 globalservice、2 session，目录默认 `run/formal`，并设置出口、外推、登录并发等默认环境变量。
- `start_cluster.sh` 先把 `LUNASERVER_FORMAL`、`LUNASERVER_ADVERTISE_HOST`、`LUNASERVER_HTTP_BIND`、`LUNASERVER_ENABLE_ADMIN` 设上默认值，然后 `exec start_formal.sh`。它不另写启动循环。
- `run_local.sh` 只有 `exec start_formal.sh`，不额外设置那些变量。
- `run_cluster_local.sh` 调用 `start_formal.sh`，目录默认 `run/cluster`，然后再单独 nohup 一个 `sess-1`（HTTP 默认 8096，游戏口默认 8402）。注释写 gateway 的 `session_addrs` 含双 Session。
- `stop_formal.sh` 读 pid 文件发 TERM，一秒后仍在的发 KILL，并尽量恢复 config 备份。
- `stop_local.sh` 是 `exec stop_formal.sh`。
- `stop_cluster.sh` 也按 pid 文件停，但等待循环最多约 10 秒，默认目录同样是 `run/formal`。它不恢复 config 备份。
- `stop_cluster_local.sh` 先看 `run/cluster` 的 pid，没有再看 `run/formal`，两处都转给 `stop_cluster.sh`。`auto` 在两边都没有 pid 时，若 `compose.yml` 有容器则 `docker compose down`。
- `run_version.sh` 只打印版本和二进制时间，不启动进程。
- `run_version_local.sh` 用 29080 一段端口自己起停一套多开进程，并跑注册登录。
- `run_midterm_local.sh` 用另一段端口起单份 session、gamedb、globalservice、gamelogic、gateway，只做 Login 冒烟。两套冒烟的端口表不一样，进程数量也不一样。
- `run_e2e_cluster.sh` 用 19080 一段端口，目录 `run/e2e`，实验开关默认关。`stop_e2e_cluster.sh` 把目录指到 `run/e2e` 后转给 `stop_formal.sh`。
- `smoke.sh` 只查一个 HTTP 口的 `/api/liveness` 和 `/api/version`，默认 8080。
- `smoke_test.sh` 查 gateway、gamelogic、globalservice、session、gamedb 多个口，并核对 JSON 里的 `service` 字段和 `/health/live`。
- `test.sh` 是分发器：`unit`、`integration`、`lowlevel` 三选一。`unit` 直接转到 `test_unit.sh`。
- `test_all.sh` 固定串行 `test_reactor.sh`、`test_unit.sh`、`test_integration.sh`，没有 `lowlevel` 分支。
- `final_e2e.sh` 只有一行 `exec test_final_e2e.sh`。
- `test_final_e2e.sh` 才是场景编排：检查 `game_tcp_e2e_client`，可选 `--start-cluster`，并按 `SCENARIOS` 跑场景。
