# MOVE 跨队列异步完成评估

## 结论

保留线上同步路径。当前玩家线程需要等待地图处理结束，异步化有机会让同分片的其他玩家前进。
但它也会把原本由玩家线程数限制的并发投递转移到地图邮箱。单图 201 人的场景尤其需要检查
地图队列深度和 ERR_OVERLOADED。尚无上线后分阶段数据，不能从 serial_queue 的 P99 单独推断收益。

## 证据与验证

- game/logic/rpc/GameLogicDispatch.cpp 的 ExecuteDispatch 在玩家线程调用 MapMailbox().TryPost，
  然后通过 ev->wait() 等待任务对象释放。在玩家队列的 std::thread 上等待仍占用该分片。
- test/player_serial_async_test.cpp 的 ProbeMailboxCompletion 用两个真实队列各一个分片和门闩，
  强制地图任务暂停。必须先观察到另一玩家前进，再放开地图，最后依次执行原玩家的完成回调和下一请求。
  该试验验证调度顺序，不代表 RPC、掉线及停止期间的完整安全性，也不衡量线上提速。
- 用同一进程、相同时间窗口的 lunaserver_move_stage_us_bucket 与 _count 计数增量求慢样本比例。
  例如统计超过 20 ms 的占比，使用 1 减去 le="20000" 桶增量除以总样本增量。零样本记为不可用。
  serial_queue 是玩家排队，ingress_fence 在入队前，worker_fence 是玩家线程内的重复校验。
  worker_busy 覆盖 ExecuteDispatch。map_round_trip 覆盖地图投递到唤醒，包含 map_queue 和 map_handle。
  map_handle 已包含帧处理和编码。不要把嵌套阶段相加或用两个 P99 相减。分桶不提供单请求因果关系。

## 允许进入原型的条件

确认 map_round_trip 在 worker_busy 中有显著长尾，同时分析 worker_fence、地图执行和排队。
如主要成本来自单图执行，先处理地图热点。后续原型只考虑普通 MOVE，按下列路径逐项测试。

1. 从玩家队列转移前保留原身份、序号、路由与地图 Owner 验证。解析结果、追踪上下文和响应对象
   必须拥有独立生命周期。现有按引用捕获的 parsed、out_frame 和 ran 在异步返回后会失效。
2. 调用 MarkAsyncInFlight。地图队列拒绝时在玩家线程清理深度，回复原错误，不推进序号。
   已接收任务执行时设置并清理 ForwardMetaContext，禁止在地图线程直接修改玩家序号。
3. 使用 CompleteAsyncInFlight 回到玩家分片，检查旧会话和迁移失效，按当前成功条件提交序号。
   明确唯一的 done 所有者。正常、取消、异常和迟到完成都只能回复一次。
4. runtime/dispatch/PlayerSerialQueue.cpp 在停止超时时会持锁销毁排队任务。
   不要从这种析构回调重入同一分片锁。检查 game/logic/rpc/GameLogicBrpcServer.cpp 中
   玩家排空、地图排空、RPC Join 的先后关系，验证超时不遗留未完成 RPC。
5. 回归同玩家预排队、跨玩家进展、重连替换、重复 seq、迁移冻结、地图投递失败及停服取消。
   对比相同负载下的端到端延迟、队列深度、拒绝、陈旧序号和内存；任何顺序或身份回归均停止推广。
