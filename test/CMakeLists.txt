# 邮件状态机单元测试（无第三方测试框架）
lunaserver_add_test(mail_unit_test
  "test/mail_unit_test.cpp;game/mail/MailTypes.cpp"
  "")

lunaserver_add_test(mail_store_receipt_test
  "test/mail_store_receipt_test.cpp;game/mail/MailStore.cpp;db/Connection.cpp;db/ConnectionPool.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${JSONCPP_LIBRARIES};${MYSQL_CLIENT_LIB}")

target_include_directories(mail_store_receipt_test PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/db ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${MYSQL_INCLUDE_DIR})

target_include_directories(mail_unit_test PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/base)

# brpc 邮件客户端（Login + MailList 等）
if(ENABLE_BRPC)
  lunaserver_add_test(mail_brpc_client
  "client/mail_brpc_client.cpp;${LUNASERVER_PROTO_GEN_DIR}/mail_brpc.pb.cc;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc"
  "${CMAKE_THREAD_LIBS_INIT};${Protobuf_LIBRARIES};${BRPC_LINK_LIBS};${OPENSSL_CRYPTO_LIB}")

  target_include_directories(mail_brpc_client PRIVATE ${BRPC_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/game/brpc)
  
  target_compile_options(mail_brpc_client PRIVATE -faligned-new)

  lunaserver_add_test(game_tcp_smoke_client
  "client/game_tcp_smoke_client.cpp;game/framing/ProtoFraming.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc"
  "${CMAKE_THREAD_LIBS_INIT};${Protobuf_LIBRARIES}")

  target_include_directories(game_tcp_smoke_client PRIVATE ${Protobuf_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/game)
  

  lunaserver_add_test(game_tcp_e2e_client
  "client/game_tcp_e2e_client.cpp;game/framing/ProtoFraming.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc"
  "${CMAKE_THREAD_LIBS_INIT};${Protobuf_LIBRARIES}")

  target_include_directories(game_tcp_e2e_client PRIVATE ${Protobuf_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/game)
  
endif()

if(ENABLE_REDIS AND ENABLE_GAME_PROTOBUF)
  lunaserver_add_test(placement_seed_tool
  "test/placement_seed_tool.cpp;game/placement/PlacementStore.cpp;game/session/SessionStore.cpp;game/session/SessionStoreLifecycle.cpp;game/session/SessionStoreReconnect.cpp;game/session/SessionStoreKick.cpp;game/session/SessionStoreSweep.cpp;game/session/SessionStoreRoute.cpp;game/session/SessionStoreSocial.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc;redis/RedisClient.cpp;redis/RedisPool.cpp;runtime/auth/SecureRandom.cpp;runtime/health/HealthyLogicSnapshot.cpp;runtime/protocol/PublicError.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;game/framing/ProtoFraming.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB};${Protobuf_LIBRARIES};${OPENSSL_CRYPTO_LIB}")

  target_compile_definitions(placement_seed_tool PRIVATE
    WEBSERVER_ENABLE_REDIS WEBSERVER_ENABLE_GAME_PROTOBUF)
  target_include_directories(placement_seed_tool PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${HIREDIS_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS} ${OPENSSL_INCLUDE_DIR})
  
endif()

# 流式文件哈希测试
lunaserver_add_test(session_lua_embed_test
  "test/session_lua_embed_test.cpp"
  "")

target_include_directories(session_lua_embed_test PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_BINARY_DIR}/generated)

lunaserver_add_test(file_hash_test
  "test/file_hash_test.cpp;base/FileHash.cpp"
  "${OPENSSL_CRYPTO_LIB}")

target_include_directories(file_hash_test PRIVATE ${CMAKE_SOURCE_DIR}/base ${OPENSSL_INCLUDE_DIR})


lunaserver_add_test(utf8_text_test
  "test/utf8_text_test.cpp"
  "")

target_include_directories(utf8_text_test PRIVATE ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/runtime)

# 阶段 1：player 串行队列有序性
lunaserver_add_test(player_serial_queue_test
  "test/player_serial_queue_test.cpp;runtime/outbox/PlayerSerialQueue.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

target_include_directories(player_serial_queue_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)


lunaserver_add_test(player_serial_shutdown_test
  "test/player_serial_shutdown_test.cpp;runtime/outbox/PlayerSerialQueue.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

target_include_directories(player_serial_shutdown_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)


lunaserver_add_test(secure_random_test
  "test/secure_random_test.cpp;runtime/auth/SecureRandom.cpp"
  "${OPENSSL_CRYPTO_LIB}")

target_include_directories(secure_random_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${OPENSSL_INCLUDE_DIR})


# 阶段 5：MapPlacement + epoch 栅栏（无 AOI/Tick）
  lunaserver_add_test(map_placement_test
  "test/map_placement_test.cpp;runtime/map/MapPlacement.cpp;runtime/map/MapInstanceRegistry.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

target_include_directories(map_placement_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)


lunaserver_add_test(map_static_data_test
  "test/map_static_data_test.cpp;runtime/map/MapStaticData.cpp;runtime/map/MapCatalog.cpp;base/FileHash.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${OPENSSL_CRYPTO_LIB};${JSONCPP_LIBRARIES}")

target_include_directories(map_static_data_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${OPENSSL_INCLUDE_DIR} ${JSONCPP_INCLUDE_DIRS})


lunaserver_add_test(map_runtime_aoi_test
  "test/map_runtime_aoi_test.cpp;${MAP_RUNTIME_SRCS};runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;runtime/map/MapStaticData.cpp;runtime/map/MapCatalog.cpp;base/FileHash.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${OPENSSL_CRYPTO_LIB};${JSONCPP_LIBRARIES}")

target_include_directories(map_runtime_aoi_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${OPENSSL_INCLUDE_DIR} ${JSONCPP_INCLUDE_DIRS})


lunaserver_add_test(aoi_present_slice_test
  "test/aoi_present_slice_test.cpp;${MAP_RUNTIME_SRCS};runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;runtime/map/MapStaticData.cpp;runtime/map/MapCatalog.cpp;base/FileHash.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${OPENSSL_CRYPTO_LIB};${JSONCPP_LIBRARIES}")

target_include_directories(aoi_present_slice_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${OPENSSL_INCLUDE_DIR} ${JSONCPP_INCLUDE_DIRS})

lunaserver_add_test(aoi_present_batch_reuse_test
  "test/aoi_present_batch_reuse_test.cpp;${MAP_RUNTIME_SRCS};runtime/aoi/AoiEvidence.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;runtime/map/MapStaticData.cpp;runtime/map/MapCatalog.cpp;base/FileHash.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${OPENSSL_CRYPTO_LIB};${JSONCPP_LIBRARIES}")

target_include_directories(aoi_present_batch_reuse_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${OPENSSL_INCLUDE_DIR} ${JSONCPP_INCLUDE_DIRS})

lunaserver_add_test(event_loop_signal_quit_test
  "test/event_loop_signal_quit_test.cpp;tcp/EventLoop.cpp;tcp/Epoller.cpp;tcp/Channel.cpp;timer/TimerQueue.cpp;timer/Timer.cpp;base/CurrentThread.cpp;base/EventLoopMetrics.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

target_include_directories(event_loop_signal_quit_test PRIVATE ${CMAKE_SOURCE_DIR}/tcp ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)

lunaserver_add_test(metrics_name_snapshot_test
  "test/metrics_name_snapshot_test.cpp"
  "")

lunaserver_add_test(status_mapping_test
  "test/status_mapping_test.cpp"
  "")

lunaserver_add_test(lock_wait_probe_test
  "test/lock_wait_probe_test.cpp"
  "")

lunaserver_add_test(ops_metrics_golden_test
  "test/ops_metrics_golden_test.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;runtime/aoi/AoiEvidence.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")


lunaserver_add_test(aoi_fanout_v2_test
  "test/aoi_fanout_v2_test.cpp;${MAP_RUNTIME_SRCS};runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;runtime/map/MapStaticData.cpp;runtime/map/MapCatalog.cpp;base/FileHash.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${OPENSSL_CRYPTO_LIB};${JSONCPP_LIBRARIES}")

target_include_directories(aoi_fanout_v2_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${OPENSSL_INCLUDE_DIR} ${JSONCPP_INCLUDE_DIRS})


lunaserver_add_test(aoi_client_model_test
  "test/aoi_client_model_test.cpp;${MAP_RUNTIME_SRCS};runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;runtime/map/MapStaticData.cpp;runtime/map/MapCatalog.cpp;base/FileHash.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${OPENSSL_CRYPTO_LIB};${JSONCPP_LIBRARIES}")

target_include_directories(aoi_client_model_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${OPENSSL_INCLUDE_DIR} ${JSONCPP_INCLUDE_DIRS})


lunaserver_add_test(bot_login_wave_test
  "test/bot_login_wave_test.cpp"
  "")

target_include_directories(bot_login_wave_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime)

lunaserver_add_test(aoi_leave_slot_test
  "test/aoi_leave_slot_test.cpp;game/framing/ProtoFraming.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${OPENSSL_CRYPTO_LIB};${Protobuf_LIBRARIES}")

target_include_directories(aoi_leave_slot_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/game ${OPENSSL_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS})


lunaserver_add_test(aoi_subscription_invariant_test
  "test/aoi_subscription_invariant_test.cpp;${MAP_RUNTIME_SRCS};runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;runtime/map/MapStaticData.cpp;runtime/map/MapCatalog.cpp;base/FileHash.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${OPENSSL_CRYPTO_LIB};${JSONCPP_LIBRARIES}")

target_include_directories(aoi_subscription_invariant_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${OPENSSL_INCLUDE_DIR} ${JSONCPP_INCLUDE_DIRS})


lunaserver_add_test(aoi_interest_bench
  "test/aoi_interest_bench.cpp;${MAP_RUNTIME_SRCS};runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;runtime/map/MapStaticData.cpp;runtime/map/MapCatalog.cpp;base/FileHash.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${OPENSSL_CRYPTO_LIB};${JSONCPP_LIBRARIES}")

target_include_directories(aoi_interest_bench PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${OPENSSL_INCLUDE_DIR} ${JSONCPP_INCLUDE_DIRS})


lunaserver_add_test(login_admission_test
  "test/login_admission_test.cpp;runtime/auth/LoginAdmission.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

target_include_directories(login_admission_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime)


lunaserver_add_test(aoi200_subscription_test
  "test/aoi200_subscription_test.cpp;${MAP_RUNTIME_SRCS};runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;runtime/map/MapStaticData.cpp;runtime/map/MapCatalog.cpp;base/FileHash.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${OPENSSL_CRYPTO_LIB};${JSONCPP_LIBRARIES}")

target_include_directories(aoi200_subscription_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${OPENSSL_INCLUDE_DIR} ${JSONCPP_INCLUDE_DIRS})


# 阶段 6：消息类型 → World / Logic 路由分类
if(ENABLE_GAME_PROTOBUF)
  lunaserver_add_test(message_route_test
  "test/message_route_test.cpp;runtime/transport/MessageRoute.cpp;game/command/CommandSpec.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc"
  "${Protobuf_LIBRARIES}")

  target_compile_definitions(message_route_test PRIVATE WEBSERVER_ENABLE_GAME_PROTOBUF)
  target_include_directories(message_route_test PRIVATE ${Protobuf_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/game)
  

  lunaserver_add_test(auth_session_boundary_test
  "test/auth_session_boundary_test.cpp"
  "lunaserver_core")

  
  lunaserver_apply_target_options(auth_session_boundary_test)

  lunaserver_add_test(asset_dirty_consistency_test
  "test/asset_dirty_consistency_test.cpp"
  "lunaserver_core")

  
  lunaserver_apply_target_options(asset_dirty_consistency_test)

  lunaserver_add_test(phase1_gateway_boundary_test
  "test/phase1_gateway_boundary_test.cpp;game/gateway/GatewayConnRegistry.cpp;game/gateway/GatewayAuthPolicy.cpp;game/framing/ProtoFraming.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc;runtime/transport/MessageRoute.cpp;game/command/CommandSpec.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${Protobuf_LIBRARIES};${CMAKE_THREAD_LIBS_INIT}")

  target_compile_definitions(phase1_gateway_boundary_test PRIVATE WEBSERVER_ENABLE_GAME_PROTOBUF)
  target_include_directories(phase1_gateway_boundary_test PRIVATE ${Protobuf_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)
  

  lunaserver_add_test(phase1_correctness_test
  "test/phase1_correctness_test.cpp"
  "lunaserver_core")

  
  lunaserver_apply_target_options(phase1_correctness_test)

  lunaserver_add_test(trusted_player_id_test
  "test/trusted_player_id_test.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc"
  "${Protobuf_LIBRARIES};${CMAKE_THREAD_LIBS_INIT}")

  target_compile_definitions(trusted_player_id_test PRIVATE WEBSERVER_ENABLE_GAME_PROTOBUF)
  target_include_directories(trusted_player_id_test PRIVATE ${Protobuf_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/game)
  

  lunaserver_add_test(placement_authority_test
  "test/placement_authority_test.cpp"
  "")

  target_include_directories(placement_authority_test PRIVATE ${CMAKE_SOURCE_DIR}/game)
  # header-only ValidateAuthorityWrite；无需 Redis 运行时

  lunaserver_add_test(placement_formal_fence_test
  "test/placement_formal_fence_test.cpp"
  "")

  target_include_directories(placement_formal_fence_test PRIVATE ${CMAKE_SOURCE_DIR}/game)

  lunaserver_add_test(command_policy_test
  "test/command_policy_test.cpp;game/command/CommandPolicy.cpp;game/command/CommandSpec.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc"
  "${Protobuf_LIBRARIES};${CMAKE_THREAD_LIBS_INIT}")

  target_compile_definitions(command_policy_test PRIVATE WEBSERVER_ENABLE_GAME_PROTOBUF)
  target_include_directories(command_policy_test PRIVATE ${Protobuf_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/runtime)
  

  lunaserver_add_test(command_route_table_test
  "test/command_route_table_test.cpp;game/command/CommandPolicy.cpp;game/command/CommandSpec.cpp;runtime/transport/MessageRoute.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc"
  "${Protobuf_LIBRARIES};${CMAKE_THREAD_LIBS_INIT}")

  target_compile_definitions(command_route_table_test PRIVATE WEBSERVER_ENABLE_GAME_PROTOBUF)
  target_include_directories(command_route_table_test PRIVATE ${Protobuf_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/runtime)
  

  lunaserver_add_test(client_protocol_test
  "test/client_protocol_test.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc"
  "${Protobuf_LIBRARIES};${CMAKE_THREAD_LIBS_INIT}")

  target_compile_definitions(client_protocol_test PRIVATE WEBSERVER_ENABLE_GAME_PROTOBUF)
  target_include_directories(client_protocol_test PRIVATE ${Protobuf_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/game)
  

  lunaserver_add_test(protocol_compat_test
  "test/protocol_compat_test.cpp"
  "${Protobuf_LIBRARIES};${CMAKE_THREAD_LIBS_INIT}")

  target_include_directories(protocol_compat_test PRIVATE ${Protobuf_INCLUDE_DIRS})
  

  lunaserver_add_test(protocol_handshake_test
  "test/protocol_handshake_test.cpp;runtime/protocol/ProtocolHandshake.cpp;runtime/protocol/PublicError.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;game/framing/ProtoFraming.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${Protobuf_LIBRARIES};${CMAKE_THREAD_LIBS_INIT}")

  target_compile_definitions(protocol_handshake_test PRIVATE WEBSERVER_ENABLE_GAME_PROTOBUF)
  target_include_directories(protocol_handshake_test PRIVATE ${Protobuf_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)
  

  lunaserver_add_test(gateway_overload_test
  "test/gateway_overload_test.cpp;runtime/outbox/PlayerSerialQueue.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

  target_include_directories(gateway_overload_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)
  

  lunaserver_add_test(phase2_transfer_snapshot_test
  "test/phase2_transfer_snapshot_test.cpp"
  "lunaserver_core")

  
  lunaserver_apply_target_options(phase2_transfer_snapshot_test)

  lunaserver_add_test(world_snapshot_test
  "test/world_snapshot_test.cpp"
  "lunaserver_core")

  
  lunaserver_apply_target_options(world_snapshot_test)

  if(ENABLE_BRPC)
    lunaserver_add_test(phase1_channel_hold_test
  "test/phase1_channel_hold_test.cpp;runtime/brpc/BrpcChannelManager.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${BRPC_LINK_LIBS};${Protobuf_LIBRARIES};${OPENSSL_CRYPTO_LIB};${CMAKE_THREAD_LIBS_INIT}")

    target_include_directories(phase1_channel_hold_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/runtime/brpc ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${BRPC_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS})
    

    lunaserver_add_test(channel_snapshot_race_test
  "test/channel_snapshot_race_test.cpp;runtime/brpc/BrpcChannelManager.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${BRPC_LINK_LIBS};${Protobuf_LIBRARIES};${OPENSSL_CRYPTO_LIB};${CMAKE_THREAD_LIBS_INIT}")

    target_include_directories(channel_snapshot_race_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/runtime/brpc ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${BRPC_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS})
    

    lunaserver_add_test(gateway_disconnect_async_test
  "test/gateway_disconnect_async_test.cpp;game/gateway/GatewayDisconnectAsync.cpp;runtime/brpc/SessionRpcClient.cpp;game/gateway/GatewayAuthClients.cpp;${LUNASERVER_PROTO_GEN_DIR}/session.pb.cc;${LUNASERVER_PROTO_GEN_DIR}/auth.pb.cc;${LUNASERVER_PROTO_GEN_DIR}/gamelogic_rpc.pb.cc;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${BRPC_LINK_LIBS};${Protobuf_LIBRARIES};${OPENSSL_CRYPTO_LIB};${CMAKE_THREAD_LIBS_INIT}")

    target_compile_definitions(gateway_disconnect_async_test PRIVATE
      WEBSERVER_ENABLE_BRPC WEBSERVER_ENABLE_GAME_PROTOBUF)
    target_include_directories(gateway_disconnect_async_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/runtime/brpc ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${BRPC_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS} ${OPENSSL_INCLUDE_DIR})
    

    lunaserver_add_test(gamedb_rpc_tool
  "test/gamedb_rpc_tool.cpp;${LUNASERVER_PROTO_GEN_DIR}/gamedb.pb.cc"
  "${BRPC_LINK_LIBS};${Protobuf_LIBRARIES};${OPENSSL_CRYPTO_LIB};${CMAKE_THREAD_LIBS_INIT}")

    target_include_directories(gamedb_rpc_tool PRIVATE ${CMAKE_SOURCE_DIR}/runtime/brpc ${BRPC_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS})
    

    lunaserver_add_test(logic_dispatch_tool
  "test/logic_dispatch_tool.cpp;${LUNASERVER_PROTO_GEN_DIR}/gamelogic_rpc.pb.cc"
  "${BRPC_LINK_LIBS};${Protobuf_LIBRARIES};${OPENSSL_CRYPTO_LIB};${CMAKE_THREAD_LIBS_INIT}")

    target_include_directories(logic_dispatch_tool PRIVATE ${CMAKE_SOURCE_DIR}/runtime/brpc ${BRPC_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS})
    
  endif()

  lunaserver_add_test(player_serial_async_test
  "test/player_serial_async_test.cpp;runtime/outbox/PlayerSerialQueue.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

  target_include_directories(player_serial_async_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)
  

  lunaserver_add_test(gateway_conn_race_test
  "test/gateway_conn_race_test.cpp;game/gateway/GatewayConnRegistry.cpp;game/gateway/GatewayAuthFlow.cpp;game/gateway/GatewayIdentity.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

  target_include_directories(gateway_conn_race_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)
  

  lunaserver_add_test(gateway_conn_bench
  "test/gateway_conn_bench.cpp;game/gateway/GatewayConnRegistry.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

  target_include_directories(gateway_conn_bench PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)
  

  lunaserver_add_test(push_admit_test
  "test/push_admit_test.cpp;runtime/outbox/PushAdmit.cpp;runtime/aoi/AoiRecipientGate.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

  target_include_directories(push_admit_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime)
  

  lunaserver_add_test(reliable_outbox_test
  "test/reliable_outbox_test.cpp;runtime/outbox/ReliableOutbox.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;game/gateway/GatewayConnRegistry.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${BRPC_LINK_LIBS};${Protobuf_LIBRARIES};${OPENSSL_CRYPTO_LIB};${CMAKE_THREAD_LIBS_INIT}")

  target_compile_definitions(reliable_outbox_test PRIVATE WEBSERVER_ENABLE_BRPC)
  target_include_directories(reliable_outbox_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${BRPC_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS})
  

  lunaserver_add_test(control_outbox_test
  "test/control_outbox_test.cpp;runtime/outbox/ControlResponseOutbox.cpp;runtime/transport/ReplyStage.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

  target_include_directories(control_outbox_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)
  

  lunaserver_add_test(gateway_logout_policy_test
  "test/gateway_logout_policy_test.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

  target_include_directories(gateway_logout_policy_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime)
  

  lunaserver_add_test(discovery_ha_test
  "test/discovery_ha_test.cpp;runtime/discovery/IServiceRegistry.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

  target_include_directories(discovery_ha_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/runtime/brpc ${CMAKE_SOURCE_DIR}/runtime/discovery ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)
  
endif()

# 阶段 3：Session 状态机（需 Redis）
if(ENABLE_GAME_PROTOBUF AND ENABLE_REDIS)
  lunaserver_add_test(session_store_test
  "test/session_store_test.cpp;game/session/SessionStore.cpp;game/session/SessionStoreLifecycle.cpp;game/session/SessionStoreReconnect.cpp;game/session/SessionStoreKick.cpp;game/session/SessionStoreSweep.cpp;game/session/SessionStoreRoute.cpp;game/session/SessionStoreSocial.cpp;game/placement/PlacementStore.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc;redis/RedisClient.cpp;redis/RedisPool.cpp;runtime/auth/SecureRandom.cpp;runtime/health/HealthyLogicSnapshot.cpp;runtime/protocol/PublicError.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;game/framing/ProtoFraming.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB};${Protobuf_LIBRARIES};${OPENSSL_CRYPTO_LIB}")

  target_compile_definitions(session_store_test PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(session_store_test PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${HIREDIS_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS} ${OPENSSL_INCLUDE_DIR})

  lunaserver_add_test(player_transfer_test
  "test/player_transfer_test.cpp;game/session/SessionStore.cpp;game/session/SessionStoreLifecycle.cpp;game/session/SessionStoreReconnect.cpp;game/session/SessionStoreKick.cpp;game/session/SessionStoreSweep.cpp;game/session/SessionStoreRoute.cpp;game/session/SessionStoreSocial.cpp;game/placement/PlacementStore.cpp;game/gateway/GatewayConnRegistry.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc;redis/RedisClient.cpp;redis/RedisPool.cpp;runtime/auth/SecureRandom.cpp;runtime/health/HealthyLogicSnapshot.cpp;runtime/protocol/PublicError.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;game/framing/ProtoFraming.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${HIREDIS_LIB};${Protobuf_LIBRARIES};${CMAKE_THREAD_LIBS_INIT};${OPENSSL_CRYPTO_LIB}")

  target_compile_definitions(player_transfer_test PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(player_transfer_test PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${HIREDIS_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS} ${OPENSSL_INCLUDE_DIR})
  
  lunaserver_add_test(placement_store_test
  "test/placement_store_test.cpp;game/placement/PlacementStore.cpp;redis/RedisClient.cpp;redis/RedisPool.cpp;runtime/health/HealthyLogicSnapshot.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB}")

  target_compile_definitions(placement_store_test PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(placement_store_test PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${HIREDIS_INCLUDE_DIR})
  

  lunaserver_add_test(map_line_test
  "test/map_line_test.cpp;game/placement/PlacementStore.cpp;redis/RedisClient.cpp;redis/RedisPool.cpp;runtime/health/HealthyLogicSnapshot.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB}")

  target_compile_definitions(map_line_test PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(map_line_test PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${HIREDIS_INCLUDE_DIR})
  

  lunaserver_add_test(map_dungeon_test
  "test/map_dungeon_test.cpp;game/placement/PlacementStore.cpp;redis/RedisClient.cpp;redis/RedisPool.cpp;runtime/health/HealthyLogicSnapshot.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB}")

  target_compile_definitions(map_dungeon_test PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(map_dungeon_test PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${HIREDIS_INCLUDE_DIR})
  

  lunaserver_add_test(map_p3_test
  "test/map_p3_test.cpp;game/placement/PlacementStore.cpp;redis/RedisClient.cpp;redis/RedisPool.cpp;runtime/health/HealthyLogicSnapshot.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB}")

  target_compile_definitions(map_p3_test PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(map_p3_test PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${HIREDIS_INCLUDE_DIR})
  

  lunaserver_add_test(map_occupancy_test
  "test/map_occupancy_test.cpp;game/placement/PlacementStore.cpp;redis/RedisClient.cpp;redis/RedisPool.cpp;runtime/health/HealthyLogicSnapshot.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB}")

  target_compile_definitions(map_occupancy_test PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(map_occupancy_test PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${HIREDIS_INCLUDE_DIR})
  

  lunaserver_add_test(placement_recovery_test
  "test/placement_recovery_test.cpp;game/placement/PlacementStore.cpp;runtime/map/PlacementRecoveryScheduler.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;redis/RedisClient.cpp;redis/RedisPool.cpp;runtime/health/HealthyLogicSnapshot.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB}")

  target_compile_definitions(placement_recovery_test PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(placement_recovery_test PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${HIREDIS_INCLUDE_DIR})
  

  lunaserver_add_test(phase3_discovery_test
  "test/phase3_discovery_test.cpp;runtime/discovery/RedisServiceRegistry.cpp;runtime/discovery/IServiceRegistry.cpp;redis/RedisClient.cpp;redis/RedisPool.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB}")

  target_compile_definitions(phase3_discovery_test PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(phase3_discovery_test PRIVATE ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/runtime/discovery ${HIREDIS_INCLUDE_DIR})
  

  lunaserver_add_test(healthy_logic_refresh_test
  "test/healthy_logic_refresh_test.cpp;runtime/health/HealthyLogicOwners.cpp;runtime/health/HealthyLogicSnapshot.cpp;runtime/auth/SecureRandom.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;runtime/discovery/RedisServiceRegistry.cpp;runtime/discovery/IServiceRegistry.cpp;game/session/SessionStore.cpp;game/session/SessionStoreLifecycle.cpp;game/session/SessionStoreReconnect.cpp;game/session/SessionStoreKick.cpp;game/session/SessionStoreSweep.cpp;game/session/SessionStoreRoute.cpp;game/session/SessionStoreSocial.cpp;game/placement/PlacementStore.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc;redis/RedisClient.cpp;redis/RedisPool.cpp;runtime/protocol/PublicError.cpp;game/framing/ProtoFraming.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB};${Protobuf_LIBRARIES};${OPENSSL_CRYPTO_LIB}")

  target_compile_definitions(healthy_logic_refresh_test PRIVATE WEBSERVER_ENABLE_REDIS
                            WEBSERVER_ENABLE_GAME_PROTOBUF)
  target_include_directories(healthy_logic_refresh_test PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/runtime/discovery ${HIREDIS_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS} ${OPENSSL_INCLUDE_DIR})
  

  lunaserver_add_test(session_grace_cas_test
  "test/session_grace_cas_test.cpp;game/session/SessionStore.cpp;game/session/SessionStoreLifecycle.cpp;game/session/SessionStoreReconnect.cpp;game/session/SessionStoreKick.cpp;game/session/SessionStoreSweep.cpp;game/session/SessionStoreRoute.cpp;game/session/SessionStoreSocial.cpp;game/placement/PlacementStore.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc;redis/RedisClient.cpp;redis/RedisPool.cpp;runtime/auth/SecureRandom.cpp;runtime/health/HealthyLogicSnapshot.cpp;runtime/protocol/PublicError.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;game/framing/ProtoFraming.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB};${Protobuf_LIBRARIES};${OPENSSL_CRYPTO_LIB}")

  target_compile_definitions(session_grace_cas_test PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(session_grace_cas_test PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${HIREDIS_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS} ${OPENSSL_INCLUDE_DIR})
  

  lunaserver_add_test(reconnect_transaction_test
  "test/reconnect_transaction_test.cpp;game/session/SessionStore.cpp;game/session/SessionStoreLifecycle.cpp;game/session/SessionStoreReconnect.cpp;game/session/SessionStoreKick.cpp;game/session/SessionStoreSweep.cpp;game/session/SessionStoreRoute.cpp;game/session/SessionStoreSocial.cpp;game/placement/PlacementStore.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc;redis/RedisClient.cpp;redis/RedisPool.cpp;runtime/auth/SecureRandom.cpp;runtime/health/HealthyLogicSnapshot.cpp;runtime/protocol/PublicError.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;game/framing/ProtoFraming.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB};${Protobuf_LIBRARIES};${OPENSSL_CRYPTO_LIB}")

  target_compile_definitions(reconnect_transaction_test PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(reconnect_transaction_test PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${HIREDIS_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS} ${OPENSSL_INCLUDE_DIR})
  

  lunaserver_add_test(redis_pool_shutdown_test
  "test/redis_pool_shutdown_test.cpp;redis/RedisClient.cpp;redis/RedisPool.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB}")

  target_compile_definitions(redis_pool_shutdown_test PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(redis_pool_shutdown_test PRIVATE ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${HIREDIS_INCLUDE_DIR})
  

  lunaserver_add_test(redis_pool_acquire_test
  "test/redis_pool_acquire_test.cpp;redis/RedisClient.cpp;redis/RedisPool.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB}")

  target_compile_definitions(redis_pool_acquire_test PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(redis_pool_acquire_test PRIVATE ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${HIREDIS_INCLUDE_DIR})
  

  lunaserver_add_test(map_lease_drill
  "test/map_lease_drill.cpp;game/placement/PlacementStore.cpp;redis/RedisClient.cpp;redis/RedisPool.cpp;runtime/health/HealthyLogicSnapshot.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB}")

  target_compile_definitions(map_lease_drill PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(map_lease_drill PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${HIREDIS_INCLUDE_DIR})
  

  lunaserver_add_test(push_replay_store_test
  "test/push_replay_store_test.cpp;game/PushReplayStore.cpp;runtime/outbox/PushReplayCache.cpp;redis/RedisClient.cpp;redis/RedisPool.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB}")

  target_compile_definitions(push_replay_store_test PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(push_replay_store_test PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${HIREDIS_INCLUDE_DIR})
  

  lunaserver_add_test(push_ack_redis_test
  "test/push_ack_redis_test.cpp;game/PushReplayStore.cpp;runtime/outbox/PushReplayCache.cpp;redis/RedisClient.cpp;redis/RedisPool.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB}")

  target_compile_definitions(push_ack_redis_test PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(push_ack_redis_test PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${HIREDIS_INCLUDE_DIR})
  

  lunaserver_add_test(push_full_snapshot_test
  "test/push_full_snapshot_test.cpp;game/PushReplayStore.cpp;runtime/outbox/PushReplayCache.cpp;redis/RedisClient.cpp;redis/RedisPool.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB};${Protobuf_LIBRARIES}")

  target_compile_definitions(push_full_snapshot_test PRIVATE
    WEBSERVER_ENABLE_REDIS WEBSERVER_ENABLE_GAME_PROTOBUF)
  target_include_directories(push_full_snapshot_test PRIVATE ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${HIREDIS_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS})
  

  lunaserver_add_test(push_replay_cache_test
  "test/push_replay_cache_test.cpp;runtime/outbox/PushReplayCache.cpp"
  "")

  target_include_directories(push_replay_cache_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime)
endif()

lunaserver_add_test(password_hash_test
  "test/password_hash_test.cpp;runtime/auth/PasswordHash.cpp"
  "${OPENSSL_CRYPTO_LIB}")

target_include_directories(password_hash_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${OPENSSL_INCLUDE_DIR})


  lunaserver_add_test(listen_bind_policy_test
  "test/listen_bind_policy_test.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

  lunaserver_add_test(role_predicate_test
  "test/role_predicate_test.cpp"
  "")

  lunaserver_add_test(safe_path_test
  "test/safe_path_test.cpp"
  "")

  target_include_directories(safe_path_test PRIVATE ${CMAKE_SOURCE_DIR}/base)
  lunaserver_add_test(http_admin_access_test
  "test/http_admin_access_test.cpp"
  "")

  target_include_directories(http_admin_access_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime)
  lunaserver_add_test(aoi_move_rotate_test
  "test/aoi_move_rotate_test.cpp"
  "")

  target_include_directories(aoi_move_rotate_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base)
  lunaserver_add_test(aoi_park_rotation_test
  "test/aoi_park_rotation_test.cpp"
  "")

  target_include_directories(aoi_park_rotation_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base)
  lunaserver_add_test(aoi_send_policy_test
  "test/aoi_send_policy_test.cpp;runtime/aoi/AoiEvidence.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

  target_include_directories(aoi_send_policy_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base)
  
  lunaserver_add_test(sendbuf_v2_test
  "test/sendbuf_v2_test.cpp"
  "")

  target_include_directories(sendbuf_v2_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime)
  lunaserver_add_test(recv_policy_test
  "test/recv_policy_test.cpp;game/gateway/GatewayConnGuard.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;runtime/protocol/ProtocolHandshake.cpp;runtime/protocol/PublicError.cpp;runtime/outbox/ControlResponseOutbox.cpp;runtime/transport/ReplyStage.cpp;game/framing/ProtoFraming.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${Protobuf_LIBRARIES}")

  target_include_directories(recv_policy_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${Protobuf_INCLUDE_DIRS})
  
  lunaserver_add_test(aoi_move_frame_size_test
  "test/aoi_move_frame_size_test.cpp;game/framing/ProtoFraming.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc"
  "${CMAKE_THREAD_LIBS_INIT};${Protobuf_LIBRARIES}")

  target_include_directories(aoi_move_frame_size_test PRIVATE ${Protobuf_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/game)
  
target_include_directories(listen_bind_policy_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime)
lunaserver_add_test(service_health_test
  "test/service_health_test.cpp;runtime/health/ServiceHealth.cpp;runtime/health/HealthDeps.cpp;runtime/health/HealthProbe.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

target_include_directories(service_health_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime)


# 阶段 6：正式模式 MySQL 边界（ForbidInit + FormalModeAllowsMysql）
if(ENABLE_MYSQL)
  lunaserver_add_test(formal_mysql_boundary_test
  "test/formal_mysql_boundary_test.cpp;db/Connection.cpp;db/ConnectionPool.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${MYSQL_CLIENT_LIB}")

  target_compile_definitions(formal_mysql_boundary_test PRIVATE WEBSERVER_ENABLE_MYSQL)
  target_include_directories(formal_mysql_boundary_test PRIVATE ${CMAKE_SOURCE_DIR}/db ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${MYSQL_INCLUDE_DIR})
  

  lunaserver_add_test(detach_join_test
  "test/detach_join_test.cpp;runtime/auth/PasswordExec.cpp;db/MetricsDbWriter.cpp;db/PlayerItemPersistQueue.cpp;db/PlayerItemStore.cpp;db/Connection.cpp;db/ConnectionPool.cpp;base/ProcessMetricsSnapshot.cpp;base/EventLoopMetrics.cpp;base/LogicMetrics.cpp;base/ProcSelfStats.cpp;base/CurrentThread.cpp;tcp/EventLoop.cpp;tcp/Epoller.cpp;tcp/Channel.cpp;timer/TimerQueue.cpp;timer/Timer.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${MYSQL_CLIENT_LIB};${OPENSSL_CRYPTO_LIB}")

  target_compile_definitions(detach_join_test PRIVATE WEBSERVER_ENABLE_MYSQL)
  target_include_directories(detach_join_test PRIVATE ${CMAKE_SOURCE_DIR}/db ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/runtime/brpc ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/tcp ${MYSQL_INCLUDE_DIR} ${OPENSSL_INCLUDE_DIR})
  
endif()

if(ENABLE_REDIS)
  lunaserver_add_test(auth_token_store_test
  "test/auth_token_store_test.cpp;runtime/brpc/AuthTokenStore.cpp;runtime/auth/SecureRandom.cpp;runtime/auth/PasswordHash.cpp;redis/RedisClient.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB};${OPENSSL_CRYPTO_LIB}")

  target_compile_definitions(auth_token_store_test PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(auth_token_store_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/runtime/brpc ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${HIREDIS_INCLUDE_DIR} ${OPENSSL_INCLUDE_DIR})
  

  lunaserver_add_test(refresh_token_race_test
  "test/refresh_token_race_test.cpp;runtime/brpc/AuthTokenStore.cpp;runtime/auth/SecureRandom.cpp;runtime/auth/PasswordHash.cpp;redis/RedisClient.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${HIREDIS_LIB};${OPENSSL_CRYPTO_LIB}")

  target_compile_definitions(refresh_token_race_test PRIVATE WEBSERVER_ENABLE_REDIS)
  target_include_directories(refresh_token_race_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/runtime/brpc ${CMAKE_SOURCE_DIR}/redis ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${HIREDIS_INCLUDE_DIR} ${OPENSSL_INCLUDE_DIR})
  
endif()

# RocksDB Demo KV 测试（需 ENABLE_ROCKSDB=ON）
if(ENABLE_ROCKSDB)
  lunaserver_add_test(rocksdb_demo_test
  "test/rocksdb_demo_test.cpp;rocksdb/RocksDbClient.cpp;rocksdb/DemoKvStore.cpp;${LUNASERVER_PROTO_GEN_DIR}/kv_demo.pb.cc;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${ROCKSDB_LIB};${Protobuf_LIBRARIES}")

  target_compile_definitions(rocksdb_demo_test PRIVATE WEBSERVER_ENABLE_ROCKSDB)
  target_include_directories(rocksdb_demo_test PRIVATE ${ROCKSDB_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/rocksdb ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)
  
endif()

# 阶段 0：Reactor / Buffer / ProtoFraming 单元测试
lunaserver_add_test(reactor_unit_test
  "test/reactor_unit_test.cpp;tcp/Buffer.cpp;game/framing/ProtoFraming.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

target_include_directories(reactor_unit_test PRIVATE ${CMAKE_SOURCE_DIR}/tcp ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)


# 阶段 0：连接 ID / 发送队列 / EPOLLOUT 集成风格测试（本地 loopback）
lunaserver_add_test(reactor_integration_test
  "test/reactor_integration_test.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;game/framing/ProtoFraming.cpp;${LUNASERVER_PROTO_GEN_DIR}/game.pb.cc;${SRC_LIST1};${SRC_LIST2};${SRC_LIST3};${SRC_LIST4};${SRC_LIST5}"
  "${CMAKE_THREAD_LIBS_INIT};${OPENSSL_CRYPTO_LIB};${JSONCPP_LIBRARIES};${Protobuf_LIBRARIES}")

target_include_directories(reactor_integration_test PRIVATE ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/tcp ${CMAKE_SOURCE_DIR}/http ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/game ${OPENSSL_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS})


# 邮件/资产相关集成测试（需 MySQL；GameLogic 路径经 lunaserver_core）
if(ENABLE_MYSQL AND ENABLE_GAME_PROTOBUF)
  lunaserver_add_test(phase3_gamedb_asset_test
  "test/phase3_gamedb_asset_test.cpp;db/Connection.cpp;db/ConnectionPool.cpp;db/GameDbOutbox.cpp;db/GameDbAssetStore.cpp;db/PlayerItemStore.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${MYSQL_CLIENT_LIB}")

  target_compile_definitions(phase3_gamedb_asset_test PRIVATE WEBSERVER_ENABLE_MYSQL)
  target_include_directories(phase3_gamedb_asset_test PRIVATE ${MYSQL_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/db ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)
  

  lunaserver_add_test(gamedb_snapshot_idempotency_test
  "test/gamedb_snapshot_idempotency_test.cpp;db/Connection.cpp;db/ConnectionPool.cpp;db/GameDbOutbox.cpp;db/GameDbAssetStore.cpp;db/PlayerItemStore.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${MYSQL_CLIENT_LIB}")

  target_compile_definitions(gamedb_snapshot_idempotency_test PRIVATE WEBSERVER_ENABLE_MYSQL)
  target_include_directories(gamedb_snapshot_idempotency_test PRIVATE ${MYSQL_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/db ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)
  

  lunaserver_add_test(gamedb_mutation_idempotency_test
  "test/gamedb_mutation_idempotency_test.cpp;db/Connection.cpp;db/ConnectionPool.cpp;db/GameDbOutbox.cpp;db/GameDbAssetStore.cpp;db/PlayerItemStore.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${MYSQL_CLIENT_LIB}")

  target_compile_definitions(gamedb_mutation_idempotency_test PRIVATE WEBSERVER_ENABLE_MYSQL)
  target_include_directories(gamedb_mutation_idempotency_test PRIVATE ${MYSQL_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/db ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)
  

  lunaserver_add_test(gamedb_mutation_atomicity_test
  "test/gamedb_mutation_atomicity_test.cpp;db/Connection.cpp;db/ConnectionPool.cpp;db/GameDbOutbox.cpp;db/GameDbAssetStore.cpp;db/PlayerItemStore.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${MYSQL_CLIENT_LIB}")

  target_compile_definitions(gamedb_mutation_atomicity_test PRIVATE WEBSERVER_ENABLE_MYSQL)
  target_include_directories(gamedb_mutation_atomicity_test PRIVATE ${MYSQL_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/db ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)
  

  lunaserver_add_test(gamedb_unknown_result_test
  "test/gamedb_unknown_result_test.cpp;db/Connection.cpp;db/ConnectionPool.cpp;db/GameDbOutbox.cpp;db/GameDbAssetStore.cpp;db/PlayerItemStore.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${MYSQL_CLIENT_LIB}")

  target_compile_definitions(gamedb_unknown_result_test PRIVATE WEBSERVER_ENABLE_MYSQL)
  target_include_directories(gamedb_unknown_result_test PRIVATE ${MYSQL_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/db ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer)
  

  lunaserver_add_test(mail_claim_integration_test
  "test/mail_claim_integration_test.cpp"
  "lunaserver_core")

  
  lunaserver_apply_target_options(mail_claim_integration_test)

  lunaserver_add_test(gamedb_mail_claim_test
  "test/gamedb_mail_claim_test.cpp"
  "lunaserver_core")

  
  lunaserver_apply_target_options(gamedb_mail_claim_test)

  lunaserver_add_test(player_profile_store_test
  "test/player_profile_store_test.cpp;db/Connection.cpp;db/ConnectionPool.cpp;db/PlayerAccountStore.cpp;db/PlayerProfileStore.cpp;db/PlayerProfileDefaults.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${MYSQL_CLIENT_LIB}")

  target_compile_definitions(player_profile_store_test PRIVATE WEBSERVER_ENABLE_MYSQL)
  target_include_directories(player_profile_store_test PRIVATE ${MYSQL_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/db ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/game)
  

  lunaserver_add_test(friend_store_test
  "test/friend_store_test.cpp;db/FriendStore.cpp;db/Connection.cpp;db/ConnectionPool.cpp;db/PlayerProfileStore.cpp;db/PlayerProfileDefaults.cpp;${LUNASERVER_PROTO_GEN_DIR}/gamedb.pb.cc;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${MYSQL_CLIENT_LIB};${Protobuf_LIBRARIES}")

  target_compile_definitions(friend_store_test PRIVATE WEBSERVER_ENABLE_MYSQL WEBSERVER_ENABLE_GAME_PROTOBUF)
  target_include_directories(friend_store_test PRIVATE ${MYSQL_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/db ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/runtime/brpc)
  

  lunaserver_add_test(last_safe_position_store_test
  "test/last_safe_position_store_test.cpp;db/Connection.cpp;db/ConnectionPool.cpp;db/LastSafePositionStore.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${MYSQL_CLIENT_LIB}")

  target_compile_definitions(last_safe_position_store_test PRIVATE WEBSERVER_ENABLE_MYSQL)
  target_include_directories(last_safe_position_store_test PRIVATE ${MYSQL_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/db ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${CMAKE_SOURCE_DIR}/runtime)
  

  lunaserver_add_test(player_mail_send_test
  "test/player_mail_send_test.cpp"
  "lunaserver_core")

  
  lunaserver_apply_target_options(player_mail_send_test)
endif()

lunaserver_add_test(egress_frame_metrics_test
  "test/egress_frame_metrics_test.cpp;runtime/aoi/AoiEvidence.cpp;runtime/aoi/AoiEvidencePrometheus.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

target_include_directories(egress_frame_metrics_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime)


lunaserver_add_test(egress_enforce_test
  "test/egress_enforce_test.cpp;runtime/aoi/AoiEvidence.cpp;runtime/aoi/AoiEgressBudget.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

target_include_directories(egress_enforce_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base)


lunaserver_add_test(reply_classify_test
  "test/reply_classify_test.cpp;runtime/aoi/AoiEvidence.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

target_include_directories(reply_classify_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base)


lunaserver_add_test(aoi_extrapolate_tick_test
  "test/aoi_extrapolate_tick_test.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

target_include_directories(aoi_extrapolate_tick_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base)


lunaserver_add_test(stalled_conn_test
  "test/stalled_conn_test.cpp;runtime/aoi/AoiEvidence.cpp"
  "${CMAKE_THREAD_LIBS_INIT}")

target_include_directories(stalled_conn_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime)


lunaserver_add_test(leave_pending_audit_test
  "test/leave_pending_audit_test.cpp;${MAP_RUNTIME_SRCS};runtime/aoi/AoiEvidence.cpp;runtime/metrics/OpsMetrics.cpp;runtime/aoi/AoiEvidencePrometheus.cpp;runtime/map/MapStaticData.cpp;runtime/map/MapCatalog.cpp;base/FileHash.cpp;base/CurrentThread.cpp;log/Logging.cpp;log/LogStream.cpp;log/LogFile.cpp;log/AsyncLogging.cpp"
  "${CMAKE_THREAD_LIBS_INIT};${OPENSSL_CRYPTO_LIB};${JSONCPP_LIBRARIES}")

target_include_directories(leave_pending_audit_test PRIVATE ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/base ${CMAKE_SOURCE_DIR}/log ${CMAKE_SOURCE_DIR}/timer ${OPENSSL_INCLUDE_DIR} ${JSONCPP_INCLUDE_DIRS})


set(_lunaserver_evidence_users
  player_serial_queue_test
  player_serial_shutdown_test
  map_runtime_aoi_test
  aoi_present_slice_test
  aoi_fanout_v2_test
  aoi_client_model_test
  aoi_subscription_invariant_test
  aoi_interest_bench
  aoi200_subscription_test
  auth_session_boundary_test
  asset_dirty_consistency_test
  phase1_correctness_test
  protocol_handshake_test
  gateway_overload_test
  phase2_transfer_snapshot_test
  world_snapshot_test
  player_serial_async_test
  reliable_outbox_test
  control_outbox_test
  placement_recovery_test
  healthy_logic_refresh_test
  placement_seed_tool
  player_transfer_test
  session_store_test
  session_grace_cas_test
  reconnect_transaction_test
  recv_policy_test
  reactor_integration_test
  phase3_gamedb_asset_test
  gamedb_snapshot_idempotency_test
  gamedb_mutation_idempotency_test
  gamedb_mutation_atomicity_test
  gamedb_unknown_result_test
  mail_claim_integration_test
  gamedb_mail_claim_test
  player_mail_send_test)
foreach(_t ${_lunaserver_evidence_users})
  if(TARGET ${_t})
    target_sources(${_t} PRIVATE ${CMAKE_SOURCE_DIR}/runtime/aoi/AoiEvidence.cpp)
  endif()
endforeach()

