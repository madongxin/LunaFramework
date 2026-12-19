# 在根目录作用域内声明模块和核心库，复用已生成的协议、Lua 目标及编译选项。

# TCP 客户端和服务端共用 game.proto 与帧编解码，不依赖内部 RPC 协议。
add_library(lunaserver_game_protocol STATIC
  "${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc"
  game/framing/ProtoFraming.cpp)
lunaserver_apply_compile_options(lunaserver_game_protocol)
target_link_libraries(lunaserver_game_protocol PUBLIC ${Protobuf_LIBRARIES} ${CMAKE_THREAD_LIBS_INIT})

# 从同一份生成清单取剩余协议。session 与 mail_brpc 引用了 game.proto。
set(_rpc_proto_sources)
foreach(_name IN LISTS LUNASERVER_PROTO_NAMES)
  if(NOT _name STREQUAL "game")
    list(APPEND _rpc_proto_sources "${LUNASERVER_PROTO_GEN_DIR}/${_name}.pb.cc")
  endif()
endforeach()
add_library(lunaserver_rpc_protocol STATIC ${_rpc_proto_sources})
lunaserver_apply_compile_options(lunaserver_rpc_protocol)
target_link_libraries(lunaserver_rpc_protocol PUBLIC lunaserver_game_protocol)

# 只包含独立工具，不引入会话、数据库或 RPC 实现。
add_library(lunaserver_crypto STATIC
  base/FileHash.cpp
  runtime/auth/SecureRandom.cpp
  runtime/auth/PasswordHash.cpp)
lunaserver_apply_compile_options(lunaserver_crypto)
target_link_libraries(lunaserver_crypto PUBLIC ${OPENSSL_CRYPTO_LIB})

# 战斗计算和 Buff 只消费配置数据。怪物 AI 与战斗世界仍由核心库管理。
add_library(lunaserver_combat STATIC
  runtime/combat/CombatCalculator.cpp
  runtime/combat/BuffRuntime.cpp)
lunaserver_apply_compile_options(lunaserver_combat)

# 基础诊断与统计不依赖具体业务、日志实现或 Reactor。
add_library(lunaserver_common STATIC ${COMMON_BASE_SRCS})
lunaserver_apply_compile_options(lunaserver_common)

# 邮件状态转换可独立测试。邮件存储及服务仍保留在核心库。
add_library(lunaserver_mail_types STATIC
  game/mail/MailTypes.cpp)
lunaserver_apply_compile_options(lunaserver_mail_types)

# 视野选择只依赖标准库，单测无需链接地图、网络或存储。
add_library(lunaserver_aoi STATIC
  runtime/aoi/AoiFanoutV2.cpp
  runtime/aoi/AoiMovePolicy.cpp)
lunaserver_apply_compile_options(lunaserver_aoi)

# 日志依赖线程标识，地图目录和实例注册均使用这套实现。
add_library(lunaserver_logging STATIC
  ${LOG_SRCS})
lunaserver_apply_compile_options(lunaserver_logging)
target_link_libraries(lunaserver_logging PUBLIC lunaserver_common ${CMAKE_THREAD_LIBS_INIT})

# 地图文件校验、解析与模板目录不依赖在线地图实例。
add_library(lunaserver_map_data STATIC
  runtime/map/MapStaticData.cpp
  runtime/map/MapCatalog.cpp)
lunaserver_apply_compile_options(lunaserver_map_data)
target_link_libraries(lunaserver_map_data PUBLIC lunaserver_crypto lunaserver_logging ${JSONCPP_LIBRARIES})

# 分配记录与本地实例注册不依赖地图文件或会话服务。
add_library(lunaserver_map_placement STATIC
  runtime/map/MapPlacement.cpp
  runtime/map/MapInstanceRegistry.cpp)
lunaserver_apply_compile_options(lunaserver_map_placement)
target_link_libraries(lunaserver_map_placement PUBLIC lunaserver_logging)

# 实体到协议的转换独立于 GameLogic 调度、地图实例和推送队列。
add_library(lunaserver_entity_snapshot STATIC
  game/logic/EntitySnapshotWriter.cpp
  game/logic/CombatEventWriter.cpp)
lunaserver_apply_compile_options(lunaserver_entity_snapshot)
target_link_libraries(lunaserver_entity_snapshot PUBLIC lunaserver_game_protocol)

# 命令规格、准入策略和路由表只消费游戏协议。
add_library(lunaserver_commands STATIC
  game/command/CommandPolicy.cpp
  game/command/CommandSpec.cpp
  runtime/dispatch/MessageRoute.cpp)
lunaserver_apply_compile_options(lunaserver_commands)
target_link_libraries(lunaserver_commands PUBLIC lunaserver_game_protocol)

# 只收集与导出 AOI 统计。依赖帧解析和在线地图的采样逻辑仍在核心库。
add_library(lunaserver_aoi_evidence STATIC
  runtime/aoi/AoiEvidence.cpp
  runtime/aoi/AoiSocketEvidence.cpp
  runtime/aoi/AoiLeaveEvidence.cpp
  runtime/aoi/AoiEvidencePrometheus.cpp)
lunaserver_apply_compile_options(lunaserver_aoi_evidence)
target_link_libraries(lunaserver_aoi_evidence PUBLIC ${CMAKE_THREAD_LIBS_INIT})

# 连接账本依赖预算策略和统计，纯可见性测试无需引入账本。
add_library(lunaserver_aoi_egress STATIC
  runtime/aoi/AoiEgressBudget.cpp)
lunaserver_apply_compile_options(lunaserver_aoi_egress)
target_link_libraries(lunaserver_aoi_egress PUBLIC lunaserver_aoi lunaserver_aoi_evidence)

# 指标聚合只消费 AOI 统计，不依赖 HTTP 管理接口或业务处理器。
add_library(lunaserver_ops_metrics STATIC
  runtime/metrics/OpsMetrics.cpp
  runtime/metrics/OpsMetricsAoi.cpp
  runtime/metrics/OpsMetricsRuntime.cpp)
lunaserver_apply_compile_options(lunaserver_ops_metrics)
target_link_libraries(lunaserver_ops_metrics PUBLIC lunaserver_aoi_evidence)

# 玩家串行队列不依赖具体的 GameLogic 请求处理器。
add_library(lunaserver_player_queue STATIC
  runtime/dispatch/PlayerSerialQueue.cpp)
lunaserver_apply_compile_options(lunaserver_player_queue)
target_link_libraries(lunaserver_player_queue PUBLIC lunaserver_ops_metrics lunaserver_logging)

# 连接池和 Redis 客户端不依赖具体的存储或会话逻辑。
add_library(lunaserver_redis STATIC
  redis/RedisClient.cpp
  redis/RedisPool.cpp)
lunaserver_apply_compile_options(lunaserver_redis)
target_link_libraries(lunaserver_redis PUBLIC lunaserver_logging ${HIREDIS_LIB})

# 分线、副本和归属校验共享 PlacementStore 与健康节点快照。
add_library(lunaserver_placement_store STATIC
  game/placement/PlacementStore.cpp
  game/placement/PlacementStoreLine.cpp
  game/placement/PlacementStoreDungeon.cpp
  game/placement/PlacementStoreReconcile.cpp
  runtime/health/HealthyLogicSnapshot.cpp)
lunaserver_apply_compile_options(lunaserver_placement_store)
target_link_libraries(lunaserver_placement_store PUBLIC lunaserver_redis)

# 持久化回放依赖 Redis 和嵌入的 Lua 脚本。
add_library(lunaserver_push_replay_store STATIC
  game/PushReplayStore.cpp)
lunaserver_apply_compile_options(lunaserver_push_replay_store)
target_link_libraries(lunaserver_push_replay_store PUBLIC lunaserver_redis)

# 进程内回放缓存可以独立于 Redis 验证。
add_library(lunaserver_push_replay_cache STATIC
  runtime/outbox/PushReplayCache.cpp)
lunaserver_apply_compile_options(lunaserver_push_replay_cache)
target_link_libraries(lunaserver_push_replay_cache PUBLIC ${CMAKE_THREAD_LIBS_INIT})

# 连接与连接池只依赖日志和 MySQL 客户端，业务仓储单独归档。
add_library(lunaserver_mysql_pool STATIC
  db/mysql/Connection.cpp
  db/mysql/ConnectionPool.cpp)
lunaserver_apply_compile_options(lunaserver_mysql_pool)
target_link_libraries(lunaserver_mysql_pool PUBLIC lunaserver_logging ${MYSQL_CLIENT_LIB})

# 迁移记录使用文件校验，不依赖玩家数据。
add_library(lunaserver_schema STATIC
  db/mysql/SchemaMigrationStore.cpp)
lunaserver_apply_compile_options(lunaserver_schema)
target_link_libraries(lunaserver_schema PUBLIC lunaserver_mysql_pool lunaserver_crypto)

# 玩家档案、账号和安全位置不依赖 GameDB RPC。
add_library(lunaserver_profile_store STATIC
  db/stores/PlayerProfileDefaults.cpp
  db/stores/PlayerProfileStore.cpp
  db/stores/PlayerAccountStore.cpp
  db/stores/AccountCharacters.cpp
  db/stores/LastSafePositionStore.cpp)
lunaserver_apply_compile_options(lunaserver_profile_store)
target_link_libraries(lunaserver_profile_store PUBLIC lunaserver_mysql_pool)

# 好友存储同时使用档案和 GameDB 协议类型。
add_library(lunaserver_friend_store STATIC
  db/stores/FriendStore.cpp
  db/stores/FriendRequestStore.cpp
  db/stores/FriendRelationStore.cpp)
lunaserver_apply_compile_options(lunaserver_friend_store)
target_link_libraries(lunaserver_friend_store PUBLIC lunaserver_profile_store lunaserver_rpc_protocol)

# 邮件入库不依赖领取与发送服务。
add_library(lunaserver_mail_store STATIC
  game/mail/MailStore.cpp
  game/mail/MailStoreQuery.cpp
  game/mail/MailClaimReceipt.cpp)
lunaserver_apply_compile_options(lunaserver_mail_store)
target_link_libraries(lunaserver_mail_store PUBLIC lunaserver_mysql_pool lunaserver_mail_types ${JSONCPP_LIBRARIES})

# 经济流水与资产事务分层，流水测试不需要资产服务。
add_library(lunaserver_economy STATIC
  db/audit/EconomyLedger.cpp)
lunaserver_apply_compile_options(lunaserver_economy)
target_link_libraries(lunaserver_economy PUBLIC lunaserver_mysql_pool ${JSONCPP_LIBRARIES})

# 资产写入依赖流水、物品存储、事务发件箱及指标。
add_library(lunaserver_asset_store STATIC
  db/stores/PlayerItemStore.cpp
  db/repo/GameDbOutbox.cpp
  db/stores/GameDbAssetStore.cpp
  db/stores/GameDbAssetMutation.cpp
  db/stores/GameDbAssetSnapshot.cpp)
lunaserver_apply_compile_options(lunaserver_asset_store)
target_link_libraries(lunaserver_asset_store PUBLIC lunaserver_economy lunaserver_ops_metrics)

# 登录准入独立于账号认证与会话管理。
add_library(lunaserver_admission STATIC
  runtime/auth/LoginAdmission.cpp)
lunaserver_apply_compile_options(lunaserver_admission)
target_link_libraries(lunaserver_admission PUBLIC ${CMAKE_THREAD_LIBS_INIT})

# 配置表解析只依赖文件校验、日志和 JSON。
add_library(lunaserver_config_tables STATIC
  runtime/config/ConfigTableCenter.cpp)
lunaserver_apply_compile_options(lunaserver_config_tables)
target_link_libraries(lunaserver_config_tables PUBLIC lunaserver_crypto lunaserver_logging ${JSONCPP_LIBRARIES})

# 链路上下文只依赖日志实现。
add_library(lunaserver_trace_context STATIC
  runtime/dispatch/TraceContext.cpp)
lunaserver_apply_compile_options(lunaserver_trace_context)
target_link_libraries(lunaserver_trace_context PUBLIC lunaserver_logging)

# 错误响应和计数不读取构建版本。
add_library(lunaserver_public_error STATIC
  runtime/protocol/PublicError.cpp)
lunaserver_apply_compile_options(lunaserver_public_error)
target_link_libraries(lunaserver_public_error PUBLIC lunaserver_game_protocol lunaserver_ops_metrics lunaserver_logging)

# 握手响应读取协议摘要和提交号。
add_library(lunaserver_handshake STATIC
  runtime/protocol/ProtocolHandshake.cpp)
lunaserver_apply_compile_options(lunaserver_handshake)
target_link_libraries(lunaserver_handshake PUBLIC lunaserver_public_error lunaserver_build_info)

# 健康响应读取构建时间和提交号。
add_library(lunaserver_service_health STATIC
  runtime/health/ServiceHealth.cpp)
lunaserver_apply_compile_options(lunaserver_service_health)
target_link_libraries(lunaserver_service_health PUBLIC ${CMAKE_THREAD_LIBS_INIT} lunaserver_build_info)

# 只有使用握手或健康响应的程序才需要构建版本。不要将此目标传递给全部核心库测试。
add_library(lunaserver_versioned_runtime INTERFACE)
target_link_libraries(lunaserver_versioned_runtime INTERFACE
  lunaserver_handshake lunaserver_service_health)

# 地图运行时按既有源码清单编译一次，AOI 测试无需拉入 Gateway、RPC 和数据库。
add_library(lunaserver_map_runtime STATIC ${MAP_RUNTIME_SRCS})
lunaserver_apply_compile_options(lunaserver_map_runtime)
target_link_libraries(lunaserver_map_runtime PUBLIC
  lunaserver_map_data lunaserver_aoi lunaserver_ops_metrics lunaserver_aoi_evidence)

# 会话与账号令牌分别依赖自己的存储实现，不经服务入口或完整核心库。
add_library(lunaserver_session_store STATIC
  game/session/SessionStore.cpp
  game/session/SessionStoreOperations.cpp
  game/session/SessionStoreLifecycle.cpp
  game/session/SessionStoreReconnect.cpp
  game/session/SessionStoreKick.cpp
  game/session/SessionStoreSweep.cpp
  game/session/SessionStoreRoute.cpp
  game/session/SessionStoreSocial.cpp)
lunaserver_apply_compile_options(lunaserver_session_store)
target_link_libraries(lunaserver_session_store PUBLIC
  lunaserver_placement_store lunaserver_public_error lunaserver_crypto lunaserver_redis)

add_library(lunaserver_auth_token_store STATIC runtime/auth/AuthTokenStore.cpp)
lunaserver_apply_compile_options(lunaserver_auth_token_store)
add_dependencies(lunaserver_auth_token_store session_lua_embed)
target_link_libraries(lunaserver_auth_token_store PUBLIC lunaserver_crypto lunaserver_redis)

add_library(lunaserver_core STATIC ${LUNASERVER_COMMON_SRCS})
add_dependencies(lunaserver_core session_lua_embed)
add_dependencies(lunaserver_placement_store session_lua_embed)
add_dependencies(lunaserver_push_replay_store session_lua_embed)
target_link_libraries(lunaserver_core
  lunaserver_map_runtime
  lunaserver_session_store
  lunaserver_auth_token_store
  lunaserver_public_error
  lunaserver_trace_context
  lunaserver_config_tables
  lunaserver_admission
  lunaserver_asset_store
  lunaserver_economy
  lunaserver_mail_store
  lunaserver_friend_store
  lunaserver_profile_store
  lunaserver_schema
  lunaserver_mysql_pool
  lunaserver_push_replay_cache
  lunaserver_push_replay_store
  lunaserver_placement_store
  lunaserver_redis
  lunaserver_player_queue
  lunaserver_ops_metrics
  lunaserver_aoi_egress
  lunaserver_aoi_evidence
  lunaserver_commands
  lunaserver_entity_snapshot
  lunaserver_map_placement
  lunaserver_map_data
  lunaserver_logging
  lunaserver_rpc_protocol
  lunaserver_crypto
  lunaserver_combat
  lunaserver_common
  lunaserver_mail_types
  lunaserver_aoi)
lunaserver_apply_target_options(lunaserver_core)
