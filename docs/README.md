# 文档索引

按主题列出还在用的入口。历史提示词在 `docs/archive/`，压测导出在 `docs/archive/data/`。这里只做索引，不改那些文档的正文。

## 架构与设计

- `docs/mmo-distributed-architecture.md`：进程划分和调用关系。
- `docs/mmo-migration/`：迁移状态、拓扑、场景和数据归属。
- `docs/design/`：AOI 扇出、权威战斗与怪物 AI（`combat-and-monster-ai-v1.md`）等设计说明。
- `docs/config_flags.md`：环境变量清单，只记录名字和默认值。

## AOI

- `docs/aoi-v1.md`、`docs/aoi_velocity_extrapolation_design.md`：兴趣圈和外推。
- `docs/aoi_subscription_contract.md`、`docs/aoi200_subscription_contract.md`：订阅约定。
- `docs/perf_audit/`：AOI、出口和回包的审计记录。

## 登录与会话

- `docs/client-protocol.md`：公网帧和登录路径。
- `docs/protocol/`：已发布描述符、错误码和频道约定。
- `docs/session-generation-redis-loss.md`：会话代次和 Redis 丢失时的行为。

## 邮件与好友

- `docs/mail_protocol_contract.md`、`docs/mail_e2e_runbook.md`：邮件协议和联调步骤。
- `docs/friend-system-server-contract.md`：好友服务端约定。

## 压测与验收

- `docs/archive/data/`：客户端移动导出、压测采样和 loadtest 目录，只保存当时的数据。
- `docs/server_movement_loadtest_report.md`、`docs/login_burst_capacity_report.md`：服务端压测结论。
- `docs/perf_audit/` 里的 acceptance 记录引用 `docs/archive/data/` 下的导出。

## 运维

- `docs/runbook/`：部署和故障处理。
- `docs/unity-integration-runbook.md`：Unity 联调怎么起服务。
- `docs/release/`：稳定版说明。
- 根目录 `AGENTS.md`：拓扑约束和构建命令。
- 根目录 `REFACTOR_NOTES.md`：整理记录。
- `docs/testing.md`：`ctest` 的 unit、aoi、integration、known_failure 怎么跑。

## 归档

- `docs/archive/`：Cursor 历史提示词和一次性稳定评估，原文没改。
- `docs/archive/progress/`：顶层进度稿和 `three_phase_remediation_steps.md`。
- `docs/archive/reports/`：没有被现行入口引用的一次性审计和压测报告。
- `docs/server_movement_loadtest_report.md`、`docs/login_burst_capacity_report.md` 仍留在顶层，作为压测结论入口。

看某一行是谁改的、又想跳过纯格式化那一次提交时，在仓库里执行：

```
git config blame.ignoreRevsFile .git-blame-ignore-revs
```

这只影响本机 git 配置，仓库不会替你改。
