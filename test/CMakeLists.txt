# 测试与客户端小工具。单模块测试直接链接所需库，跨模块测试统一使用 lunaserver_core。

# ---------- 客户端工具（轻量独立目标） ----------
if(ENABLE_BRPC AND ENABLE_GAME_PROTOBUF)
  lunaserver_add_test(mail_brpc_client
    "client/mail_brpc_client.cpp"
    "lunaserver_rpc_protocol;${CMAKE_THREAD_LIBS_INIT};${Protobuf_LIBRARIES};${BRPC_LINK_LIBS};${OPENSSL_CRYPTO_LIB}")
  target_include_directories(mail_brpc_client PRIVATE
    ${CMAKE_SOURCE_DIR}/game ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/runtime/brpc
    ${BRPC_INCLUDE_DIR} ${Protobuf_INCLUDE_DIRS} ${OPENSSL_INCLUDE_DIR})
  target_compile_options(mail_brpc_client PRIVATE -faligned-new)
endif()

if(ENABLE_GAME_PROTOBUF)
  lunaserver_add_test(game_tcp_smoke_client
    "client/game_tcp_smoke_client.cpp"
    "lunaserver_game_protocol")
  target_include_directories(game_tcp_smoke_client PRIVATE
    ${CMAKE_SOURCE_DIR}/game ${Protobuf_INCLUDE_DIRS})

  lunaserver_add_test(game_tcp_e2e_client
    "client/game_tcp_e2e_client.cpp"
    "lunaserver_game_protocol")
  target_include_directories(game_tcp_e2e_client PRIVATE
    ${CMAKE_SOURCE_DIR}/game ${Protobuf_INCLUDE_DIRS})

  lunaserver_add_test(protocol_compat_test
    "test/protocol_compat_test.cpp"
    "${Protobuf_LIBRARIES}")
  target_include_directories(protocol_compat_test PRIVATE ${Protobuf_INCLUDE_DIRS})
endif()

# 只使用头文件实现或生成常量。沿用服务编译宏和头文件路径，避免依赖整个核心库。
# session_lua_embed_test 的生成顺序仍由根目录的 session_lua_embed 依赖保证。
set(_LUNASERVER_HEADER_TESTS
  aoi_extrapolate_tick_test
  item_mutation_key_test
  bot_login_wave_test
  safe_position_throttle_test
  gateway_identity_config_test
  gateway_logout_policy_test
  http_admin_access_test
  listen_bind_policy_test
  lock_wait_probe_test
  placement_authority_test
  placement_formal_fence_test
  role_predicate_test
  safe_path_test
  sendbuf_v2_test
  session_lua_embed_test
  status_mapping_test
  utf8_text_test)

# 独立模块的测试保留生产编译宏，只链接所测模块及其传递依赖。
function(lunaserver_add_module_test name)
  add_executable(${name} "${name}.cpp")
  lunaserver_apply_compile_options(${name})
  target_compile_options(${name} PRIVATE -faligned-new)
  if(ARGN)
    target_link_libraries(${name} ${ARGN})
  endif()
endfunction()

foreach(_t IN LISTS _LUNASERVER_HEADER_TESTS)
  lunaserver_add_module_test(${_t} ${CMAKE_THREAD_LIBS_INIT})
endforeach()

foreach(_t IN ITEMS file_hash_test secure_random_test password_hash_test)
  lunaserver_add_module_test(${_t} lunaserver_crypto)
endforeach()

lunaserver_add_module_test(combat_calculator_test lunaserver_combat)
lunaserver_add_module_test(crash_handler_test lunaserver_common)
lunaserver_add_module_test(mail_unit_test lunaserver_mail_types)
lunaserver_add_module_test(aoi_visibility_test lunaserver_aoi)
lunaserver_add_module_test(aoi_move_policy_test lunaserver_aoi)
lunaserver_add_module_test(map_static_data_test lunaserver_map_data)

# 只使用地图或存储 API 的目标不需要完整核心库。保留原目标名和集成测试标签。
foreach(_t IN ITEMS
    map_runtime_aoi_test
    aoi_present_slice_test
    aoi_present_batch_reuse_test
    aoi_subscription_invariant_test
    aoi_interest_bench
    aoi200_subscription_test
    leave_pending_audit_test)
  lunaserver_add_module_test(${_t} lunaserver_map_runtime)
endforeach()
# 这两个用例还会调用发送端的移动预算决策。
foreach(_t IN ITEMS aoi_fanout_v2_test aoi_client_model_test)
  lunaserver_add_module_test(${_t} lunaserver_map_runtime lunaserver_aoi_egress)
endforeach()

foreach(_t IN ITEMS
    placement_seed_tool session_store_test session_grace_cas_test reconnect_transaction_test)
  lunaserver_add_module_test(${_t} lunaserver_session_store)
endforeach()
foreach(_t IN ITEMS auth_token_store_test refresh_token_race_test)
  lunaserver_add_module_test(${_t} lunaserver_auth_token_store)
endforeach()
lunaserver_add_module_test(push_full_snapshot_test lunaserver_push_replay_store lunaserver_game_protocol)

lunaserver_add_module_test(map_placement_test lunaserver_map_placement)
lunaserver_add_module_test(log_retention_test lunaserver_logging)
lunaserver_add_module_test(entity_snapshot_writer_test lunaserver_entity_snapshot)
lunaserver_add_module_test(combat_push_queue_test lunaserver_combat pthread)
lunaserver_add_module_test(combat_event_writer_test lunaserver_entity_snapshot)
lunaserver_add_module_test(command_policy_test lunaserver_commands)
lunaserver_add_module_test(command_route_table_test lunaserver_commands)
lunaserver_add_module_test(message_route_test lunaserver_commands)
lunaserver_add_module_test(client_protocol_test lunaserver_game_protocol)
lunaserver_add_module_test(trusted_player_id_test lunaserver_game_protocol)

foreach(_t IN ITEMS
    aoi_leave_slot_test
    aoi_move_frame_size_test)
  lunaserver_add_module_test(${_t} lunaserver_game_protocol)
endforeach()

lunaserver_add_module_test(reply_classify_test lunaserver_aoi_evidence lunaserver_game_protocol)
foreach(_t IN ITEMS
    egress_frame_metrics_test
    stalled_conn_test)
  lunaserver_add_module_test(${_t} lunaserver_aoi_evidence)
endforeach()

foreach(_t IN ITEMS
    egress_enforce_test
    aoi_viewer_layer_test
    aoi_token_bucket_test
    aoi_move_rotate_test
    aoi_park_rotation_test
    aoi_send_policy_test)
  lunaserver_add_module_test(${_t} lunaserver_aoi_egress)
endforeach()

lunaserver_add_module_test(ops_metrics_golden_test lunaserver_ops_metrics)

foreach(_t IN ITEMS
    player_serial_queue_test
    player_serial_shutdown_test
    player_serial_async_test
    gateway_overload_test)
  lunaserver_add_module_test(${_t} lunaserver_player_queue)
endforeach()

foreach(_t IN ITEMS
    redis_pool_shutdown_test
    redis_pool_acquire_test)
  lunaserver_add_module_test(${_t} lunaserver_redis)
endforeach()

foreach(_t IN ITEMS
    placement_store_test
    map_line_test
    map_dungeon_test
    map_p3_test
    map_occupancy_test
    map_lease_drill)
  lunaserver_add_module_test(${_t} lunaserver_placement_store)
endforeach()

foreach(_t IN ITEMS
    push_replay_store_test
    push_ack_redis_test)
  lunaserver_add_module_test(${_t} lunaserver_push_replay_store)
endforeach()

lunaserver_add_module_test(push_replay_cache_test lunaserver_push_replay_cache)
lunaserver_add_module_test(formal_mysql_boundary_test lunaserver_mysql_pool)
lunaserver_add_module_test(schema_migration_test lunaserver_schema)
lunaserver_add_module_test(mail_store_receipt_test lunaserver_mail_store)
lunaserver_add_module_test(friend_store_test lunaserver_friend_store)
lunaserver_add_module_test(economy_ledger_test lunaserver_economy)

foreach(_t IN ITEMS
    player_profile_store_test
    last_safe_position_store_test)
  lunaserver_add_module_test(${_t} lunaserver_profile_store)
endforeach()

foreach(_t IN ITEMS
    phase3_gamedb_asset_test
    gamedb_snapshot_idempotency_test
    gamedb_mutation_idempotency_test
    gamedb_mutation_atomicity_test
    gamedb_unknown_result_test)
  lunaserver_add_module_test(${_t} lunaserver_asset_store)
endforeach()

lunaserver_add_module_test(login_admission_test lunaserver_admission)
lunaserver_add_module_test(config_table_center_test lunaserver_config_tables)
lunaserver_add_module_test(trace_context_test lunaserver_trace_context)
lunaserver_add_module_test(protocol_handshake_test lunaserver_handshake)
lunaserver_add_module_test(service_health_test lunaserver_service_health)
lunaserver_add_module_test(metrics_name_snapshot_test ${CMAKE_THREAD_LIBS_INIT})

# ---------- 统一链接 lunaserver_core 的测试与压测工具 ----------
set(_LUNASERVER_CORE_TESTS
  # 邮件与通用基础
  event_loop_signal_quit_test
  formal_failpoint_gate_test
  maintenance_gm_audit_test
  node_drain_and_failover_test
  ops_polish_test
  detach_join_test

  # Reactor / TCP / 队列 / 发送策略
  reactor_unit_test
  reactor_integration_test
  recv_policy_test

  # 协议 / 路由 / Gateway / 编排 / 准入
  auth_session_boundary_test
  asset_dirty_consistency_test
  phase1_gateway_boundary_test
  phase1_correctness_test
  phase2_transfer_snapshot_test
  world_snapshot_test
  phase1_channel_hold_test
  channel_snapshot_race_test
  gateway_rpc_call_test
  gateway_disconnect_async_test
  gamedb_rpc_tool
  logic_dispatch_tool
  gateway_conn_race_test
  gateway_conn_bench
  push_admit_test
  reliable_outbox_test
  control_outbox_test
  discovery_ha_test
  combat_skill_flow_test
  account_characters_integration
  account_characters_test
  archer_profession_test
  monster_ai_fsm_test

  # Redis / Session / Placement / Push Replay 集成测试与工具
  player_transfer_test
  placement_recovery_test
  phase3_discovery_test
  healthy_logic_refresh_test

  # MySQL / GameDB / 好友 / 邮件集成测试
  mail_claim_integration_test
  gamedb_mail_claim_test
  player_mail_send_test
)

foreach(_t ${_LUNASERVER_CORE_TESTS})
  lunaserver_add_core_test(${_t})
endforeach()

# 其余核心库测试不需要握手或健康响应，提交号更新时无需重新链接。
foreach(_t IN ITEMS
    maintenance_gm_audit_test node_drain_and_failover_test ops_polish_test
    recv_policy_test)
  target_link_libraries(${_t} lunaserver_versioned_runtime)
endforeach()
