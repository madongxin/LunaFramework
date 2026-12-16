# 同负载复测记录方式

保持公网规格和现有整形规则不变。新版本部署后，选择两台 Gateway 在线人数与地图分线
稳定的窗口，例如 180 秒。在每台 Gateway 分别保存起止时刻完整 /metrics 输出，文件名按
实例配对。确保进程和版本未切换，并记录两个时间点。计数器重置后重采。

    python3 scripts/egress_scenarios.py --seconds 180 --pair gw0.a gw0.b --pair gw1.a gw1.b

脚本按各实例计数差累加，分别输出应用帧速率和每帧加 66 字节的项目估算值。仅在内存里
与 2.6、5、10 Mbps 假设值相减。余量为负表示该模型下的缺口。拒绝的帧、TCP 分段、
合包及重传都可能改变结论。不能据此预测改带宽后的 RTT、丢包率或承载人数。
实际带宽实验仍冻结。

## 小包实验如何对照

Gateway 默认关闭合包。仅在隔离环境设置 LUNASERVER_PUSH_BATCH_SMALL=1 做第二组，
保持限速、机器人数量、场景和测试时长相同。对照组不设置该变量。两组都先跑预热。

只有同连接、无积压、单帧不超过 512 字节的普通施法、Buff 和非击杀伤害进入实验。
每帧仍独立准入，TCP_CORK 在首帧后约 1 ms 的事件循环回调中解除，或累计达到
1400 字节提前解除。调度延迟会拉长窗口。控制帧会先解除合包，不等待定时器。
可靠封装、移动和其他回复不参与合包。内核仍可分段，不保证一组对应一个 TCP 段。

计数器统计应用帧，不能用每帧加 66 字节的估算证明合包收益。对照时另取同时间段网卡
发送字节、TCP 段和重传增量，核对技能响应与控制消息尾延迟、队列拒绝和断线。
若出现控制消息延迟回退、顺序异常或重传恶化，停止实验，移除变量再启动测试实例。

## 区分流量和拥塞

- 按 kind 对比 lunaserver_reply_bytes_total、lunaserver_reply_frames_total 和
  lunaserver_reply_failures_total 的增量。它们是 reply 的子集，不能再加到总量上。
- lunaserver_push_merge_candidate_total 除以 lunaserver_push_small_total 的增量得到
  普通推送路径在 1 ms、1400 字节假设窗口中的候选比例。仅观察该路径，其他控制消息可能
  插队，也可能已被内核合包。分母为零时不报告比例。
- lunaserver_socket_refused_total 统计写尝试，lunaserver_gateway_push_rejected_total
  统计 Gateway 拒绝的消息。二者与 GameLogic 的拒绝数分别看，避免重复计入。
- 联合检查 [aoi_stall] 日志中的 in_flight、present、scheduled、held、reliable_depth 与
  control_blocked。每台网关最多每 10 秒取一次最老样本，繁忙的槽可能被跳过。
- FirstFPS 正常集体下线前的 Logs/combat-bots-*-logout.csv 是累计快照。
  使用 scripts/combat_coverage.py 的 --bots 参数指定文件，--logic 可重复传入归档和当前日志。
  --start 和 --end 使用服务端日志时间，格式 YYYYMMDD HH:MM:SS，区间左闭右开。
  累计客户端成功不等于选定窗口内服务端成功。无绑定 ID 的机器人单列，避免缩小分母。
