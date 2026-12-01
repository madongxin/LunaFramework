# 配置开关清单

只记录当前代码和文档里的环境变量。不改名字，不改默认值。
「进程读取」指 `.h/.cpp` 里去掉注释后仍作为字符串字面量出现（含 `getenv`、`Env*`、`EnvU32`、failpoint 参数）。
`scripts/start_formal.sh` 列只表示该脚本是否写了这个名字。

## 本轮改成走 EnvConfig 辅助函数

判定与原来的 `strcmp` 相同，才替换。

| 名字 | 现在 | 原因 |
|------|------|------|
| `LUNASERVER_FORMAL`（`FormalModeEnabled`） | `EnvFlagTruthy` | 仍是 1 / true / TRUE / on |
| `ExperimentalFeatureEnabled` 的名字参数 | `EnvFlagTruthy` | 空名字仍先返回 false |
| `LUNASERVER_ALLOW_UNSAFE_DEBUG_COMMANDS` | `EnvFlagTruthy` | Formal 下仍恒为 false |
| `LUNASERVER_HTTP_MONITOR_OPEN` | `EnvFlagTruthy` | 仍是 1 / true / TRUE / on |
| `LUNASERVER_AOI_V2_RADIUS_CELLS` | `EnvNonEmpty` | 空串仍返回 -1，负数仍返回 -1 |
| `LUNASERVER_EGRESS_SHARED_CLASS_KBIT` | `EnvNonEmpty` | 空串仍返回 0，非空仍走原来的 `MoveEnvInt` |

## 有意留在原地的直接 getenv

| 位置 | 名字 | 不改的原因 |
|------|------|------------|
| `runtime/config/FormalMode.h` `AdminHttpEnabled` | `LUNASERVER_ENABLE_ADMIN` | 只认 1 / true，不认 TRUE / on。`EnvFlagTruthy` 会放宽 |
| `runtime/config/BindAddressPolicy.h` | `LUNASERVER_ALLOW_PUBLIC_BIND` | 只认 1 / true / TRUE，不认 on |
| `runtime/brpc/GameLogicBrpcServer.cpp` | `LUNASERVER_FORMAL` | 只认 1 / true，用来 `SetRequireLease`。与 `FormalModeEnabled` 不是同一判定 |
| `runtime/protocol/ProtocolHandshake.cpp` `EnvU32` | 握手超时若干 `LUNASERVER_*` | `strtoul`，大于 3600000 或非数字回默认。不是 `atoi` 再夹紧 |
| `db/GameDbAssetStore.cpp` failpoint | `LUNASERVER_FAILPOINT_MUTATION_*` | 名字是参数；非空且不是 `0` 开头才触发 |

## 进程读取

| 名字 | 默认 | 作用 | 实验性 | 读取位置 | start_formal |
|------|------|------|--------|----------|--------------|
| `LUNASERVER_ADVERTISE_HOST` | 未设置（调用方常回退 127.0.0.1）； | 对外广告主机名； | 否 | `runtime/config/ProcessEnvConfig.h` | 是 |
| `LUNASERVER_ALLOW_LEGACY_NO_HELLO` | 见读取处 | 见读取处 | 见读取处 | `runtime/config/FormalMode.h` | 否 |
| `LUNASERVER_ALLOW_PUBLIC_BIND` | 见读取处 | 见读取处 | 见读取处 | `runtime/config/BindAddressPolicy.h` | 是 |
| `LUNASERVER_ALLOW_UNSAFE_DEBUG_COMMANDS` | 见读取处 | 见读取处 | 见读取处 | `runtime/config/FormalMode.h` | 否 |
| `LUNASERVER_AOI_EXTRAPOLATE` | 开（未设置/空=开；显式 0 关） | AOI 速度外推（P1g@905）； | 否（已验收默认开） | `runtime/config/MoveSendConfig.h` | 是 |
| `LUNASERVER_AOI_FAR_KEYFRAME_MS` | 10000； | 远处移动实体关键帧间隔（C1）； | 否 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_AOI_LEAVE_RETRY_MAX_MS` | 600000； | LEAVE 未确认最长补发； | 否 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_AOI_MEMBERSHIP_UNIFIED` | 关； | Move/RefreshViewers/sync_pose/SyncVisibleSubject 统一兴趣集判定（进入/离开半径 + cap 200） | 是 | `runtime/aoi/AoiMembership.h` | 否 |
| `LUNASERVER_AOI_MOVE_TOMB_MS` | 5000； | LEAVE 后拒收该实体 MOVE 的墓碑窗口；ENTER 提前解除 | 否（待压测校准） | `runtime/aoi/AoiOutboundOrder.h` | 否 |
| `LUNASERVER_AOI_PRESENT_SLICE_N` | 64； | 呈现线程一次持锁最多处理实体数； | 否（待压测校准） | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_AOI_PRESENT_SLICE_PAUSE_US` | 200； | 两片之间停顿，让 Move 抢锁； | 否（待压测校准） | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_AOI_PRESENT_SLICE_US` | 2000； | 呈现线程一次持锁最长微秒； | 否（待压测校准） | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_AOI_TRACE` | 关（恰好 "1" 才开）； | 打开 AOI 追踪环形缓冲； | 是（诊断） | `runtime/aoi/AoiTraceConfig.h` | 否 |
| `LUNASERVER_AOI_TRACE_CAP` | 由调用方传入的 kTraceCapDefault；合法范围 [16, kTraceCapMax] | 追踪环容量； | 是 | `runtime/aoi/AoiTraceConfig.h` | 否 |
| `LUNASERVER_AOI_TRACE_MAX_VIEWERS` | 0（不限制）；合法 1..10000； | 追踪观察者上限； | 是 | `runtime/aoi/AoiTraceConfig.h` | 否 |
| `LUNASERVER_AOI_TRACE_SAMPLE` | 1；合法 1..10000； | 采样间隔； | 是 | `runtime/aoi/AoiTraceConfig.h` | 否 |
| `LUNASERVER_AOI_V2_CAP_SLACK` | 8； | 见读取处 | 是 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_AOI_V2_FAR_INTERVAL_MS` | 1000； | 见读取处 | 是 | `runtime/config/MoveSendConfig.h` | 是 |
| `LUNASERVER_AOI_V2_HYSTERESIS` | 见读取处 | 见读取处 | 见读取处 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_AOI_V2_LAYERS` | 关（恰好 "1" 才开）； | AOI V2 分层/可见集/滞回； | 是 | `runtime/config/MoveSendConfig.h` | 是 |
| `LUNASERVER_AOI_V2_LEAVE_EXTRA_CELLS` | 1； | 见读取处 | 是 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_AOI_V2_NEAR_METERS` | 32； | 见读取处 | 是 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_AOI_V2_RADIUS_CELLS` | 未设置=-1（不覆盖图实例半径）； | 覆盖 AOI 半径格数（clamp 0..8） | 是（AOI V2） | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_AOI_V2_VISIBLE_SET` | 见读取处 | 见读取处 | 见读取处 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_BOOTSTRAP_DDL` | 见读取处 | 见读取处 | 见读取处 | `runtime/config/FormalMode.h` | 否 |
| `LUNASERVER_BUILD_ID` | 未设置则用 LUNASERVER_GIT_SHA； | Hello 中的服务端 build id； | 否 | `runtime/config/ProcessEnvConfig.h` | 否 |
| `LUNASERVER_CHAT_MAX_BYTES` | 800； | 见读取处 | 否 | `game/GameLogicEnvConfig.h` | 否 |
| `LUNASERVER_CHAT_MAX_CP` | 200； | 见读取处 | 否 | `game/GameLogicEnvConfig.h` | 否 |
| `LUNASERVER_CHAT_PER_PLAYER` | 5； | 见读取处 | 否 | `game/GameLogicEnvConfig.h` | 否 |
| `LUNASERVER_CHAT_WINDOW_SEC` | 2； | 见读取处 | 否 | `game/GameLogicEnvConfig.h` | 否 |
| `LUNASERVER_CONNECT_RATE_MAX` | 80；合法 1..100000； | 网关连接速率上限； | 否 | `runtime/config/NetIoEnvConfig.h` | 是 |
| `LUNASERVER_DISCOVERY_POLL_SEC` | 5.0；<1.0 回退 5.0； | 服务发现轮询间隔； | 否 | `apps/bootstrap/BootstrapEnvConfig.h` | 否 |
| `LUNASERVER_DRAIN_SEC` | 调用方默认；合法 0..60； | 优雅退出排空秒数； | 否 | `apps/bootstrap/BootstrapEnvConfig.h` | 否 |
| `LUNASERVER_EGRESS_BUDGET_MBPS` | 2.4；下限 0.1； | 整机出口预算 Mbps（SharedClass 未设时）； | 否 | `runtime/config/NetIoEnvConfig.h` | 是 |
| `LUNASERVER_EGRESS_ENFORCE` | 开； | 独立出口预算强制； | 否（正式默认，不依赖 AOI_V2_ | `runtime/config/MoveSendConfig.h` | 是 |
| `LUNASERVER_EGRESS_HEADROOM_PERCENT` | 85； | 见读取处 | 否 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_EGRESS_MOVE_FLOOR_PERCENT` | 20； | 见读取处 | 否 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_EGRESS_RETRANS_RESERVE_PERCENT` | 5； | 重传预留，可用额度乘 (100-该值)%； | 否 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_EGRESS_SHARED_CLASS_KBIT` | 未设置=0（回退 LUNASERVER_EGRESS_BUDGET_MBPS）； | tc 共用游戏类 ceil（kbit） | 否 | `runtime/config/MoveSendConfig.h` | 是 |
| `LUNASERVER_ENABLE_ADMIN` | 见读取处 | 见读取处 | 见读取处 | `runtime/config/FormalMode.h` | 否 |
| `LUNASERVER_ENABLE_ASAN_CRASH` | 关（恰好 "1"）； | 管理口允许触发 ASan 崩溃； | 是（仅调试） | `apps/bootstrap/BootstrapEnvConfig.h` | 否 |
| `LUNASERVER_ENABLE_ETCD_V2` | 关（恰好 "1"）； | 启用遗留 etcd v2 发现； | 是 | `runtime/config/NetIoEnvConfig.h` | 否 |
| `LUNASERVER_EXPERIMENTAL_PLACEMENT_RECOVERY` | 见读取处 | 见读取处 | 见读取处 | `apps/bootstrap/PeriodicTasks.cpp` | 否 |
| `LUNASERVER_EXTRAP_ERROR_CM` | 100； | 外推误差超过多少厘米才补发； | 否（待压测校准） | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_EXTRAP_KEYFRAME_MS` | 4000； | 近处移动实体关键帧间隔； | 否（待压测校准） | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_FAILPOINT_ABORT_AFTER_COMMIT` | 关（首字符 '1'）； | 提交后 _exit(97)； | 是（仅测试） | `runtime/config/FailpointEnvConfig.h` | 否 |
| `LUNASERVER_FAILPOINT_DELAY_MS` | 未设置； | GameDB 提交后、响应前 usleep 延迟； | 是（仅测试） | `runtime/config/FailpointEnvConfig.h` | 否 |
| `LUNASERVER_FAILPOINT_MUTATION_AFTER_BAG` | 见读取处 | 见读取处 | 见读取处 | `db/GameDbAssetStore.cpp` | 否 |
| `LUNASERVER_FAILPOINT_MUTATION_AFTER_VERSION` | 见读取处 | 见读取处 | 见读取处 | `db/GameDbAssetStore.cpp` | 否 |
| `LUNASERVER_FAILPOINT_MUTATION_COMMIT_FAIL` | 见读取处 | 见读取处 | 见读取处 | `db/GameDbAssetStore.cpp` | 否 |
| `LUNASERVER_FAILPOINT_MUTATION_FINALIZE_FAIL` | 见读取处 | 见读取处 | 见读取处 | `db/GameDbAssetStore.cpp` | 否 |
| `LUNASERVER_FAILPOINT_MUTATION_OUTBOX_FAIL` | 见读取处 | 见读取处 | 见读取处 | `db/GameDbAssetStore.cpp` | 否 |
| `LUNASERVER_FAR_SILENCE_MS` | 15000； | 远层硬静默上限； | 否 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_FORBID_MYSQL` | 关； | 禁止本进程初始化 MySQL 连接池； | 否（数据边界） | `apps/bootstrap/StartDeps.cpp`, `db/DbEnvConfig.h` | 否 |
| `LUNASERVER_FORCE_NOT_READY` | 关； | 健康检查强制 not-ready（演练）； | 是 | `runtime/health/HealthDeps.cpp`, `runtime/config/NetIoEnvConfig.h` | 否 |
| `LUNASERVER_FORMAL` | 见读取处 | 见读取处 | 见读取处 | `log/LogEnvConfig.h`, `runtime/config/FormalMode.h`, `runtime/brpc/GameLogicBrpcServer.cpp` | 是 |
| `LUNASERVER_FRAMES_PER_WAKE` | 64； | 见读取处 | 否 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_FRAME_CAP_LOGIN` | 64KiB； | 见读取处 | 否 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_FRAME_CAP_PRELOGIN` | 16KiB； | 见读取处 | 否 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_FRIEND_BLOCK_MAX_COUNT` | 100；合法 1..500； | 黑名单分页上限； | 否 | `runtime/config/FriendEnvConfig.h` | 否 |
| `LUNASERVER_FRIEND_MAX_COUNT` | 100；<=0 回退 100； | 好友列表分页/上限； | 否 | `runtime/config/FriendEnvConfig.h` | 否 |
| `LUNASERVER_FRIEND_PRESENCE_BATCH_MAX` | 200； | 见读取处 | 否 | `runtime/config/FriendEnvConfig.h` | 否 |
| `LUNASERVER_FRIEND_PRESENCE_QUEUE_MAX` | 4096； | 见读取处 | 否 | `runtime/config/FriendEnvConfig.h` | 否 |
| `LUNASERVER_FRIEND_PRESENCE_WINDOW_MS` | 400； | 见读取处 | 否 | `runtime/config/FriendEnvConfig.h` | 否 |
| `LUNASERVER_FRIEND_RATE_PER_DAY` | 见读取处 | 见读取处 | 见读取处 | `runtime/config/FriendEnvConfig.h` | 否 |
| `LUNASERVER_FRIEND_RATE_PER_HOUR` | 见读取处 | 见读取处 | 见读取处 | `runtime/config/FriendEnvConfig.h` | 否 |
| `LUNASERVER_FRIEND_RATE_PER_MINUTE` | 10 / 50 / 200； | 见读取处 | 否 | `runtime/config/FriendEnvConfig.h` | 否 |
| `LUNASERVER_FRIEND_REQUEST_EXPIRE_DAYS` | 7；范围 1..90； | 见读取处 | 否 | `runtime/config/FriendEnvConfig.h` | 否 |
| `LUNASERVER_FRIEND_REQUEST_MAX_PENDING` | 50；范围 1..200； | 见读取处 | 否 | `runtime/config/FriendEnvConfig.h` | 否 |
| `LUNASERVER_GATEWAY_INSTANCES` | 2； | 出口预算按网关实例均分； | 否 | `runtime/config/MoveSendConfig.h` | 是 |
| `LUNASERVER_HEARTBEAT_INTERVAL_MS` | 见读取处 | 见读取处 | 见读取处 | `runtime/protocol/ProtocolHandshake.cpp` | 否 |
| `LUNASERVER_HEARTBEAT_MIN_INTERVAL_MS` | 见读取处 | 见读取处 | 见读取处 | `runtime/protocol/ProtocolHandshake.cpp` | 否 |
| `LUNASERVER_HELLO_DEADLINE_MS` | 见读取处 | 见读取处 | 见读取处 | `runtime/protocol/ProtocolHandshake.cpp` | 否 |
| `LUNASERVER_HTTP_ACCESS_TOKEN` | 未设置/空=无配置令牌； | HTTP 管理口访问令牌； | 否 | `runtime/config/ProcessEnvConfig.h` | 是 |
| `LUNASERVER_HTTP_BIND` | 127.0.0.1； | 管理 HTTP 监听地址； | 否 | `apps/bootstrap/BootstrapEnvConfig.h` | 是 |
| `LUNASERVER_HTTP_IO_THREADS` | 调用方默认；合法 1..64； | 管理 HTTP IO 线程数； | 否 | `apps/bootstrap/BootstrapEnvConfig.h` | 否 |
| `LUNASERVER_HTTP_MONITOR_OPEN` | 见读取处 | 见读取处 | 见读取处 | `runtime/auth/HttpAdminAccess.h` | 是 |
| `LUNASERVER_IDLE_TIMEOUT_MS` | 见读取处 | 见读取处 | 见读取处 | `runtime/protocol/ProtocolHandshake.cpp` | 是 |
| `LUNASERVER_INSTANCE_ID` | 未设置； | 多开实例身份（gw-0/gl-1/sess-0）； | 否 | `runtime/config/ProcessEnvConfig.h` | 是 |
| `LUNASERVER_KICK_NOTIFY_GRACE_MS` | 无（仅当 REPLACE_GRACE_SEC 未设置时回退）；合法 <=30000 | 旧版 Kick 宽限毫秒； | 否（兼容） | `runtime/config/SessionTimingConfig.h` | 否 |
| `LUNASERVER_LOGIN_AUTH_INFLIGHT` | base； | 见读取处 | 否 | `runtime/config/LoginAdmissionConfig.h` | 否 |
| `LUNASERVER_LOGIN_BIND_INFLIGHT` | auth 上限； | 见读取处 | 否 | `runtime/config/LoginAdmissionConfig.h` | 是 |
| `LUNASERVER_LOGIN_ENTER_INFLIGHT` | auth 上限； | 见读取处 | 否 | `runtime/config/LoginAdmissionConfig.h` | 是 |
| `LUNASERVER_LOGIN_INFLIGHT_MAX` | 256； | 登录编排外层 inflight 上限； | 否 | `runtime/config/LoginAdmissionConfig.h` | 是 |
| `LUNASERVER_LOGIN_RECONNECT_RESERVE` | 32； | 预留给重连的尾部名额； | 否 | `runtime/config/LoginAdmissionConfig.h` | 是 |
| `LUNASERVER_LOGIN_SESSION_INFLIGHT` | auth 上限； | 见读取处 | 否 | `runtime/config/LoginAdmissionConfig.h` | 否 |
| `LUNASERVER_LOG_JSON` | 跟随 LUNASERVER_FORMAL 首字符是否为 '1' | 显式 0 关 / 显式 1 开 JSON 日志； | 否 | `log/LogEnvConfig.h` | 是 |
| `LUNASERVER_MAIL_DELIVER_TOKEN` | 未设置； | 内部邮件投递令牌； | 否 | `runtime/config/ProcessEnvConfig.h` | 否 |
| `LUNASERVER_MAIL_DEV_SKIP_SESSION` | 见读取处 | 见读取处 | 见读取处 | `runtime/config/FormalMode.h` | 否 |
| `LUNASERVER_MAP_LINE_SYNC_MS` | 调用方默认（未设或 <500 不覆盖）； | 分线推送最小间隔； | 否 | `runtime/config/NetIoEnvConfig.h` | 否 |
| `LUNASERVER_MAX_FRAME_BYTES` | 调用方 kMaxFrameSize； | Proto 单帧上限； | 否 | `runtime/config/NetIoEnvConfig.h` | 否 |
| `LUNASERVER_MIN_CLIENT_VERSION` | 未设置=不校验； | 拒绝过旧客户端版本； | 否 | `runtime/config/ProcessEnvConfig.h` | 否 |
| `LUNASERVER_MOVE_BATCH_MIN` | 8； | MOVE 批最小事件数； | 否 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_MOVE_TRACE` | 关（恰好 "1" 才开）； | MapRuntime 热路径 move-trace INFO； | 是（排障） | `runtime/config/MoveSendConfig.h` | 是 |
| `LUNASERVER_NAME_QUERY_PER_PLAYER` | 8； | 见读取处 | 否 | `game/GameLogicEnvConfig.h` | 否 |
| `LUNASERVER_NAME_QUERY_WINDOW_SEC` | 10； | 见读取处 | 否 | `game/GameLogicEnvConfig.h` | 否 |
| `LUNASERVER_NEAR_QUOTA_PERCENT` | 60（formal 启动脚本抬到 75）； | 近层 MOVE 出口配额占比； | 否 | `runtime/config/MoveSendConfig.h` | 是 |
| `LUNASERVER_NEAR_SILENCE_MS` | 3000； | 近层硬静默上限； | 否 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_PLACEMENT_IDLE_IV` | 5.0；<=0.5 回退 5.0； | Placement idle 扫描间隔秒； | 否 | `apps/bootstrap/BootstrapEnvConfig.h` | 否 |
| `LUNASERVER_PLACEMENT_RECOVER_IV` | 5.0；<=0.5 回退 5.0； | Placement 恢复调度间隔秒； | 否 | `apps/bootstrap/BootstrapEnvConfig.h` | 否 |
| `LUNASERVER_PLACEMENT_SCAN_COUNT` | 不覆盖；>0 才生效； | Placement 扫描批量； | 否 | `apps/bootstrap/BootstrapEnvConfig.h` | 否 |
| `LUNASERVER_PROFILE_DEFAULTS` | 未设置； | 角色属性默认值配置文件路径； | 否 | `runtime/config/ProcessEnvConfig.h` | 否 |
| `LUNASERVER_PUBLIC_GAME_PORT` | 未设置； | /api/gateway 返回的公网游戏端口覆盖； | 否 | `runtime/config/ProcessEnvConfig.h` | 否 |
| `LUNASERVER_READ_BACKPRESSURE` | 关（首字符 '1'）； | 读侧反压； | 是 | `runtime/config/NetIoEnvConfig.h` | 否 |
| `LUNASERVER_READ_PAUSE_HIGH_PERCENT` | 50； | 回包队列高水位（相对 Outbox 上限）；经 ReplyQueueHigh 使用； | 否 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_READ_PAUSE_LOW_PERCENT` | 25； | 回包队列低水位；经 ReplyQueueLow 使用； | 否 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_READ_PAUSE_MAX_MS` | 3000； | 见读取处 | 否 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_READ_WAKE_BYTES` | 256 | 读唤醒字节阈值； | 否 | `runtime/config/NetIoEnvConfig.h` | 否 |
| `LUNASERVER_REDIS_PREFIX` | 未设置； | Redis key 前缀； | 否 | `runtime/config/ProcessEnvConfig.h` | 否 |
| `LUNASERVER_RUN_DIR` | 未设置； | 运行时目录（inventory.tsv 等）； | 否 | `runtime/config/ProcessEnvConfig.h` | 是 |
| `LUNASERVER_SAFE_POS_FLUSH_DIST` | 4.f；合法 (0, 1000)； | 安全坐标刷盘距离阈值； | 否 | `game/GameLogicEnvConfig.h` | 否 |
| `LUNASERVER_SAFE_POS_FLUSH_MS` | 调用方初值；合法 0..120000； | 安全坐标刷盘间隔； | 否 | `game/GameLogicEnvConfig.h` | 否 |
| `LUNASERVER_SCHEMA_SHA256` | 未设置则用编译期 LUNASERVER_SCHEMA_SHA256； | 覆盖协议 schema； | 否 | `runtime/config/ProcessEnvConfig.h` | 否 |
| `LUNASERVER_SENDBUF_V2` | 关（首字符为 '1' 即开，不要求恰好单字符）； | 发送缓冲 V2； | 是 | `runtime/config/NetIoEnvConfig.h` | 否 |
| `LUNASERVER_SESSION_GRACE_SEC` | 45（调用方初值）；合法 1..3600； | GameLogic 断线宽限秒数； | 否 | `runtime/config/SessionTimingConfig.h` | 否 |
| `LUNASERVER_SESSION_REPLACE_GRACE_SEC` | 3.0；合法 0..30； | 顶号/替换后 Kick 通知宽限（秒）； | 否 | `runtime/config/SessionTimingConfig.h` | 是 |
| `LUNASERVER_SESSION_SWEEP` | 未设置则按 role/instance 推断； | 强制 Session 清扫 leader； | 否 | `apps/bootstrap/BootstrapEnvConfig.h` | 否 |
| `LUNASERVER_SLOW_CLEAR_MS` | 30000； | 慢客户端恢复后清除降级标记的等待； | 否 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_SLOW_CLOSE_MS` | 90000； | 持续过慢则断开连接的阈值； | 否 | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_SLOW_DEGRADE_MS` | 10000； | 慢客户端开始降级发送的阈值； | 否（待压测校准） | `runtime/config/MoveSendConfig.h` | 否 |
| `LUNASERVER_SNAPSHOT_AOI_MAX` | 200；合法 1..4096； | 全量快照 AOI 实体上限； | 否 | `game/GameLogicEnvConfig.h` | 否 |
| `REDIS_CMD_TIMEOUT_MS` | 500；合法 200..5000； | hiredis 单命令超时； | 否 | `redis/RedisEnvConfig.h` | 否 |

## 未读取

文档或注释里有这些名字，进程代码不把它们当环境变量读。不删除。

| 名字 | 说明 |
|------|------|
| `LUNASERVER_FAR_MOVE_INTERVAL_MS` | 设计文档旧开关。读取函数已删除，代码不再 getenv。 |
| `LUNASERVER_AOI_V2_RECONCILE` | `docs/design/aoi_fanout_v2_server.md` 预留，未实现。 |
| `LUNASERVER_AOI_V2_RECONCILE_SEC` | 同上，建议周期，未实现。 |
| `LUNASERVER_AOI_V2_VISIBLE_CAP` | 设计文档预留，代码未读。 |
| `LUNASERVER_EXTRAP_ERROR_M` | 文档旧名，单位米。代码读的是 `LUNASERVER_EXTRAP_ERROR_CM`。 |
| `LUNASERVER_FRIEND_BLOCK_MAX` | 协议文档旧名。代码读 `LUNASERVER_FRIEND_BLOCK_MAX_COUNT`。 |
| `LUNASERVER_EXPERIMENTAL_DYNAMIC_SCALE` | 只在 e2e / stable_gate 脚本里出现。 |
| `LUNASERVER_EXPERIMENTAL_REGISTRY_OUTAGE` | 只在 e2e / stable_gate 脚本里出现。 |

端口、冒烟、迁移脚本用的 `LUNASERVER_HTTP_*`、`LUNASERVER_GAME_G*`、`LUNASERVER_SMOKE_*`、`LUNASERVER_MYSQL_*`、`LUNASERVER_JOBS` 等由 shell 读取，不进服务器进程。它们不在上表。
