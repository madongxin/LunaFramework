# 战斗压测复核

同一地图、同一分线、同一在线人数预热后选取 180 秒。保留两次抓取的进程版本、
时间和成功施法人数。计数器只比较同进程增量，进程重启后重新采样。

## 收件范围与积压

- GameLogic 设置 LUNASERVER_MONSTER_BUFF_SCOPE=1 时，怪物 Buff 取事件坐标周围的玩家，
  并保留同地图最近一次施法玩家。沿用 LUNASERVER_COMBAT_AOI_RADIUS_M，默认 55 米。
  这不是怪物订阅快照。晚进入范围不补旧飘字，离开范围可能靠客户端到期清理。
  先检查范围边界、施法者、死亡、归位和掉线重进的表现。
- 分 target 和 action 查看 lunaserver_combat_buff_recipients_total 增量除以
  lunaserver_combat_buff_events_total 增量。零事件不算比率。实际网关写入看
  lunaserver_reply_frames_total 和 lunaserver_reply_failures_total 的 buff 分类。
- Gateway 设置 LUNASERVER_MOVE_BEFORE_COMBAT=1 时，只在恢复可写且可靠和控制队列
  不阻塞时给待发 MOVE 一次机会。与范围过滤分轮测试。小包合并继续关闭。
- 两个实验开关默认关闭，回退时移除相应变量并在下次获准重启时生效。
  核对 [aoi_stall] 的 age_ms、frame_hold_ms、since_commit_ms、swaps、partial、
  unsent 与 app_bytes。sample_age_ms 为 -1 表示没有当前帧样本。账本年龄不能当作客户端延迟。

## 分片与技能

按 kind 和 stage 看 lunaserver_dispatch_over_20ms_total 增量除以
lunaserver_dispatch_samples_total 增量。queue 只计进入 Dispatch 的命令，worker 包括
其他任务及异步完成回调。dispatch_prior_total 记录慢等待之前紧邻的任务类型，
不能证明因果。dispatch_depth_peak 是启动以来取任务时的就绪深度峰值，不含异步挂起列表。

按 stage 看 lunaserver_combat_stage_us_total 和 lunaserver_combat_stage_samples_total。
request 覆盖整个技能处理，resolve 只含战斗内核调用，skill_output、tick_output 包含嵌套的
grouped_push 耗时，禁止相加。grouped_push 测调用返回时间，不代表客户端收包。

## 机器人与磁盘

    python3 scripts/combat_coverage.py --bots bots.csv --logic logic.log --start "20261216 23:49:35" --end "20261216 23:52:35" --require-pct 95
    python3 scripts/log_capacity.py --sample-seconds 30

机器人下线 CSV 是全程累计，验收按窗口内服务端成功人数除以机器人总数。
名单包含未绑定机器人。选择阈值后未达标退出 2。没有客户端名单时不要用登出人数作为通过依据。

磁盘工具达到容量警戒线时退出 1。logical_Bps 包括套接字等写系统调用，
storage_Bps 是进程记账的存储写入，不能与块设备吞吐直接相加。日志净增长包含轮转归档，
可能因清理变成负数。没有权限读取的进程不计入。只列出过期候选文件，不删除日志。
