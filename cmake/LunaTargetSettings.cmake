# 所有服务和测试目标创建后，统一设置头文件路径、警告选项与 CTest 标签。

# 这些用例读 Redis 或 MySQL。ctest -L unit 不跑它们。
set(_luna_integration_tests
  auth_token_store_test
  friend_store_test
  gamedb_mail_claim_test
  gamedb_mutation_atomicity_test
  gamedb_mutation_idempotency_test
  gamedb_snapshot_idempotency_test
  gamedb_unknown_result_test
  healthy_logic_refresh_test
  last_safe_position_store_test
  mail_claim_integration_test
  map_dungeon_test
  map_line_test
  map_occupancy_test
  map_p3_test
  phase3_discovery_test
  phase3_gamedb_asset_test
  placement_recovery_test
  placement_store_test
  player_mail_send_test
  player_profile_store_test
  player_transfer_test
  push_ack_redis_test
  push_full_snapshot_test
  push_replay_store_test
  reconnect_transaction_test
  redis_pool_shutdown_test
  refresh_token_race_test
  session_grace_cas_test
  session_store_test
  metrics_name_snapshot_test)
set(_luna_known_failures)
set(_lunaserver_target_dirs "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/test")
foreach(_dir ${_lunaserver_target_dirs})
get_property(_lunaserver_targets DIRECTORY "${_dir}" PROPERTY BUILDSYSTEM_TARGETS)
foreach(_t ${_lunaserver_targets})
  get_target_property(_typ ${_t} TYPE)
  if(_typ STREQUAL "EXECUTABLE" OR _typ STREQUAL "STATIC_LIBRARY")
    target_include_directories(${_t} BEFORE PRIVATE ${CMAKE_SOURCE_DIR}/runtime/discovery
                                                     ${CMAKE_SOURCE_DIR}/interfaces)
    target_include_directories(${_t} PRIVATE ${LUNASERVER_BASE_INCLUDES})
    get_target_property(_srcs ${_t} SOURCES)
    if(_srcs MATCHES "SessionStore" OR _t STREQUAL "session_lua_embed_test")
      add_dependencies(${_t} session_lua_embed)
    endif()
    target_compile_options(${_t} PRIVATE -Wall)
    if(LUNASERVER_WERROR)
      target_compile_options(${_t} PRIVATE -Werror)
    endif()
  endif()
  if(_typ STREQUAL "EXECUTABLE" AND _t MATCHES "_test$")
    set(_labels unit)
    list(FIND _luna_integration_tests "${_t}" _luna_int_idx)
    if(NOT _luna_int_idx EQUAL -1)
      set(_labels integration)
    endif()
    if(_t MATCHES "aoi")
      if(_labels STREQUAL "integration")
        set(_labels "integration;aoi")
      else()
        set(_labels "unit;aoi")
      endif()
    endif()
    list(FIND _luna_known_failures "${_t}" _luna_kf_idx)
    if(NOT _luna_kf_idx EQUAL -1)
      set(_labels "${_labels};known_failure")
    endif()
    if(_t STREQUAL "protocol_compat_test")
      add_test(NAME protocol_compat_test
        COMMAND bash "${CMAKE_SOURCE_DIR}/cmake/run_protocol_compat_ctest.sh"
                "${CMAKE_SOURCE_DIR}" $<TARGET_FILE:protocol_compat_test>)
    else()
      add_test(NAME ${_t} COMMAND ${_t} WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    endif()
    set_tests_properties(${_t} PROPERTIES LABELS "${_labels}")
  endif()
endforeach()
endforeach()
