
cmake_minimum_required(VERSION 3.10)
project(LunaServer)

# 供 Cursor/VS Code（Microsoft C++、clangd）跳转定义/实现
set(CMAKE_EXPORT_COMPILE_COMMANDS ON CACHE BOOL "Export compile_commands.json for IDE" FORCE)

set(LUNASERVER_BASE_INCLUDES
    ${CMAKE_SOURCE_DIR}/runtime/discovery
    ${CMAKE_SOURCE_DIR}/interfaces
    ${CMAKE_SOURCE_DIR}/base
    ${CMAKE_SOURCE_DIR}/tcp
    ${CMAKE_SOURCE_DIR}/log
    ${CMAKE_SOURCE_DIR}/http
    ${CMAKE_SOURCE_DIR}/timer
    ${CMAKE_SOURCE_DIR}/db
    ${CMAKE_SOURCE_DIR}/db/mysql
    ${CMAKE_SOURCE_DIR}/db/repo
    ${CMAKE_SOURCE_DIR}/db/stores
    ${CMAKE_SOURCE_DIR}/db/audit
    ${CMAKE_SOURCE_DIR}/redis
    ${CMAKE_SOURCE_DIR}/runtime
    ${CMAKE_SOURCE_DIR}/runtime/aoi
    ${CMAKE_SOURCE_DIR}/runtime/combat
    ${CMAKE_SOURCE_DIR}/runtime/map
    ${CMAKE_SOURCE_DIR}/runtime/health
    ${CMAKE_SOURCE_DIR}/runtime/config
    ${CMAKE_SOURCE_DIR}/runtime/transport
    ${CMAKE_SOURCE_DIR}/runtime/outbox
    ${CMAKE_SOURCE_DIR}/runtime/auth
    ${CMAKE_SOURCE_DIR}/runtime/protocol
    ${CMAKE_SOURCE_DIR}/runtime/metrics
    ${CMAKE_SOURCE_DIR}/game/gateway
    ${CMAKE_SOURCE_DIR}/game/gateway/tcp
    ${CMAKE_SOURCE_DIR}/game/gateway/auth
    ${CMAKE_SOURCE_DIR}/game/gateway/scene
    ${CMAKE_SOURCE_DIR}/game/gateway/clients
    ${CMAKE_SOURCE_DIR}/game/gateway/push
    ${CMAKE_SOURCE_DIR}/game/gateway/conn
    ${CMAKE_SOURCE_DIR}/game/logic
    ${CMAKE_SOURCE_DIR}/game/session
    ${CMAKE_SOURCE_DIR}/game/social
    ${CMAKE_SOURCE_DIR}/game/mail
    ${CMAKE_SOURCE_DIR}/game/placement
    ${CMAKE_SOURCE_DIR}/game/command
    ${CMAKE_SOURCE_DIR}/game/framing
    ${CMAKE_SOURCE_DIR}/apps
    ${CMAKE_BINARY_DIR}/generated
    ${CMAKE_BINARY_DIR}/generated/proto
)

# 正式栈四件套恒开：源码已去掉 WEBSERVER_ENABLE_{MYSQL,GAME_PROTOBUF,REDIS,BRPC} 条件编译。
option(ENABLE_MYSQL "Build MySQL connection pool (libmysqlclient)" ON)
option(ENABLE_GAME_PROTOBUF "Game TCP gateway (protobuf)" ON)
option(ENABLE_REDIS "Game session store (hiredis)" ON)
option(ENABLE_BRPC "baidu brpc (Auth/Session/Logic/Push/GameDB)" ON)
option(LUNASERVER_ENABLE_FIXED_ADMIN_PASSWORDS
  "Allow hardcoded demo/asan admin /login passwords (dev/debug only)" OFF)
if(NOT ENABLE_MYSQL OR NOT ENABLE_GAME_PROTOBUF OR NOT ENABLE_REDIS OR NOT ENABLE_BRPC)
  message(FATAL_ERROR
    "ENABLE_MYSQL/GAME_PROTOBUF/REDIS/BRPC must all be ON "
    "(source no longer supports WEBSERVER_ENABLE_* feature cuts).")
endif()

file(SHA256 "${CMAKE_SOURCE_DIR}/proto/game.proto" LUNASERVER_SCHEMA_SHA256)
execute_process(
  COMMAND git rev-parse HEAD
  WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
  OUTPUT_VARIABLE LUNASERVER_GIT_SHA
  OUTPUT_STRIP_TRAILING_WHITESPACE
  ERROR_QUIET)
if(NOT LUNASERVER_GIT_SHA)
  set(LUNASERVER_GIT_SHA "unknown")
endif()
# 客户端只使用协议摘要。提交号变化只更新 BuildInfo.cpp 包含的版本头。
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated")
configure_file(
  "${CMAKE_SOURCE_DIR}/cmake/build_schema_gen.h.in"
  "${CMAKE_BINARY_DIR}/generated/build_schema_gen.h"
  @ONLY)
configure_file(
  "${CMAKE_SOURCE_DIR}/cmake/build_info_gen.h.in"
  "${CMAKE_BINARY_DIR}/generated/build_info_gen.h"
  @ONLY)
message(STATUS "protocol schema_sha256=${LUNASERVER_SCHEMA_SHA256}")
message(STATUS "git sha=${LUNASERVER_GIT_SHA}")

set(CMAKE_CXX_COMPILER "g++")
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# 不覆盖 CMake 的 Release 优化选项。-Werror 只在 LUNASERVER_WERROR=ON 时打开。
option(LUNASERVER_WERROR "Treat compiler warnings as errors" OFF)
if(DEFINED ENV{LUNASERVER_WERROR})
  if("$ENV{LUNASERVER_WERROR}" STREQUAL "1" OR "$ENV{LUNASERVER_WERROR}" STREQUAL "ON")
    set(LUNASERVER_WERROR ON)
  endif()
endif()
set(CMAKE_CXX_FLAGS_DEBUG "-O0 -g")
message(STATUS "C++ standard: ${CMAKE_CXX_STANDARD} (required=${CMAKE_CXX_STANDARD_REQUIRED})")

# Threads 探测必须在 -fsanitize=* 之前，否则 TSan 会让 FindThreads 失败
find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(JSONCPP jsoncpp)
link_libraries(${JSONCPP_LIBRARIES})

option(ENABLE_ASAN "Build with AddressSanitizer" OFF)
option(ENABLE_UBSAN "Build with UndefinedBehaviorSanitizer" OFF)
option(ENABLE_TSAN "Build with ThreadSanitizer" OFF)
if(ENABLE_ASAN AND ENABLE_TSAN)
  message(FATAL_ERROR "ENABLE_ASAN and ENABLE_TSAN are mutually exclusive")
endif()
if(ENABLE_ASAN)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fsanitize=address -fno-omit-frame-pointer")
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=address")
endif()
if(ENABLE_UBSAN)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fsanitize=undefined -fno-omit-frame-pointer")
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=undefined")
endif()
if(ENABLE_TSAN)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fsanitize=thread -fno-omit-frame-pointer")
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=thread")
endif()

# 默认关闭。打开后用 gcov 记行覆盖，不作为 CI 必过项。
option(LUNASERVER_COVERAGE "Compile and link with gcov line coverage" OFF)
if(LUNASERVER_COVERAGE)
  if(ENABLE_ASAN OR ENABLE_TSAN OR ENABLE_UBSAN)
    message(FATAL_ERROR "LUNASERVER_COVERAGE cannot be combined with sanitizers")
  endif()
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} --coverage -O0 -g")
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} --coverage")
endif()

# 小内存开发机即使串行构建，GNU ld 也可能因缓存符号表而耗尽内存。
# 仅在主机内存不超过 4 GiB 且链接器支持时默认启用，可通过 CMake 选项关闭。
set(_low_memory_link_default OFF)
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  cmake_host_system_information(RESULT _host_mb QUERY TOTAL_PHYSICAL_MEMORY)
  if(_host_mb LESS_EQUAL 4096)
    execute_process(COMMAND "${CMAKE_LINKER}" --help OUTPUT_VARIABLE _ld_help ERROR_QUIET)
    if(_ld_help MATCHES "--no-keep-memory")
      set(_low_memory_link_default ON)
    endif()
  endif()
endif()
option(LUNASERVER_LOW_MEMORY_LINK "Reduce GNU ld memory use in Debug builds" ${_low_memory_link_default})
if(LUNASERVER_LOW_MEMORY_LINK)
  set(CMAKE_EXE_LINKER_FLAGS_DEBUG "${CMAKE_EXE_LINKER_FLAGS_DEBUG} -Wl,--no-keep-memory")
endif()

# 随 -B 构建目录变化，避免 build-asan 等污染默认 build/test
set(EXECUTABLE_OUTPUT_PATH ${CMAKE_BINARY_DIR}/test/)

# 流式文件哈希 FileHash（OpenSSL EVP）
find_path(OPENSSL_INCLUDE_DIR openssl/evp.h PATHS /usr/include /usr/local/include)
find_library(OPENSSL_CRYPTO_LIB NAMES crypto PATHS /usr/lib64 /usr/lib /usr/local/lib64)
if(NOT OPENSSL_INCLUDE_DIR OR NOT OPENSSL_CRYPTO_LIB)
  message(FATAL_ERROR "OpenSSL crypto not found (needed by base/FileHash). Install openssl-devel.")
endif()
message(STATUS "OpenSSL crypto: include=${OPENSSL_INCLUDE_DIR} lib=${OPENSSL_CRYPTO_LIB}")

aux_source_directory(base SRC_LIST1)
# 独立的基础组件只编译一次。PacketTiming 和 ResourceWatchdog 仍随核心库构建。
set(COMMON_BASE_SRCS
  base/CrashHandler.cpp
  base/CurrentThread.cpp
  base/EventLoopMetrics.cpp
  base/LogicMetrics.cpp
  base/ProcSelfStats.cpp
  base/ProcessMetricsSnapshot.cpp
  base/PrometheusClient.cpp)
list(REMOVE_ITEM SRC_LIST1 ${COMMON_BASE_SRCS})
# 独立归档，避免提交号变化更新整个核心库，导致所有测试重新链接。
list(FILTER SRC_LIST1 EXCLUDE REGEX "(^|/)BuildInfo[.]cpp$")
# FileHash 与另外两个 OpenSSL 工具统一归档，避免重复加入核心库。
list(FILTER SRC_LIST1 EXCLUDE REGEX "(^|/)FileHash[.]cpp$")
add_library(lunaserver_build_info STATIC base/BuildInfo.cpp)
aux_source_directory(tcp SRC_LIST2)
aux_source_directory(http SRC_LIST3)
aux_source_directory(timer SRC_LIST4)
aux_source_directory(log LOG_SRCS)

set(GAME_TCP_GATEWAY_SRCS
  game/gateway/tcp/GameTcpGateway.cpp
  game/gateway/tcp/GameTcpGatewayInternal.cpp
  game/gateway/tcp/GameTcpGatewayMoveFlush.cpp
  game/gateway/tcp/GameTcpGatewaySend.cpp
  game/gateway/tcp/GameTcpGatewayLifecycle.cpp
  game/gateway/tcp/GameTcpGatewayAuthFrames.cpp
  game/gateway/tcp/GameTcpGatewayControlFrames.cpp
  game/gateway/tcp/GameTcpGatewayOnMessage.cpp)

set(MAP_RUNTIME_SRCS
  runtime/map/MapRuntime.cpp
  runtime/map/MapRuntimeVisibility.cpp
  runtime/map/MapRuntimeInterest.cpp
  runtime/map/MapRuntimeQueries.cpp
  runtime/map/MapRuntimeInternal.cpp
  runtime/map/MapRuntimePresent.cpp
  runtime/map/MapRuntimeSync.cpp
  runtime/map/MapRuntimeMove.cpp
  runtime/map/MapRuntimeEnterLeave.cpp
  runtime/map/MapRuntimeAoiPending.cpp)

set(COMBAT_RUNTIME_SRCS
  runtime/combat/MonsterAiFsm.cpp
  runtime/combat/CombatWorld.cpp
  runtime/combat/CombatWorldSkills.cpp
  runtime/combat/CombatWorldTick.cpp)

set(SRC_GAME "")
if(ENABLE_GAME_PROTOBUF)
  find_package(Protobuf REQUIRED)
  set(LUNASERVER_PROTO_GEN_DIR "${CMAKE_BINARY_DIR}/generated/proto")
  file(MAKE_DIRECTORY "${LUNASERVER_PROTO_GEN_DIR}")
  set(LUNASERVER_PROTO_NAMES
    auth forward game gamedb gamelogic_rpc gateway_push mail_brpc session)
  set(LUNASERVER_PROTO_INPUTS "")
  foreach(_proto_name ${LUNASERVER_PROTO_NAMES})
    list(APPEND LUNASERVER_PROTO_INPUTS "${CMAKE_SOURCE_DIR}/proto/${_proto_name}.proto")
  endforeach()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${LUNASERVER_PROTO_INPUTS})
  # protoc 会重写所有输出。先在构建目录暂存，成功后只更新内容变化的文件，
  # 避免无关的协议头时间戳变化触发大量 C++ 重编译。
  set(_proto_stage "${CMAKE_BINARY_DIR}/generated/proto-stage")
  file(MAKE_DIRECTORY "${_proto_stage}")
  execute_process(
    COMMAND ${Protobuf_PROTOC_EXECUTABLE}
            -I "${CMAKE_SOURCE_DIR}/proto"
            --cpp_out "${_proto_stage}"
            ${LUNASERVER_PROTO_INPUTS}
    RESULT_VARIABLE _lunaserver_proto_rc
  )
  if(NOT _lunaserver_proto_rc EQUAL 0)
    message(FATAL_ERROR "protoc failed while writing ${_proto_stage}")
  endif()
  foreach(_proto_name IN LISTS LUNASERVER_PROTO_NAMES)
    foreach(_suffix IN ITEMS pb.h pb.cc)
      configure_file(
        "${_proto_stage}/${_proto_name}.${_suffix}"
        "${LUNASERVER_PROTO_GEN_DIR}/${_proto_name}.${_suffix}"
        COPYONLY)
    endforeach()
  endforeach()
  list(APPEND SRC_GAME
    game/logic/GameLogic.cpp
    game/logic/ServiceCommandDispatch.cpp
    game/logic/GameLogicInternal.cpp
    game/logic/GameLogicAoiPublisher.cpp
    game/logic/GameLogicAuth.cpp
    game/logic/GameLogicAssets.cpp
    game/logic/GameLogicItemCommands.cpp
    game/logic/GameLogicCombat.cpp
    game/logic/GameLogicMap.cpp
    game/logic/GameLogicEnterMap.cpp
    game/logic/GameLogicSpawn.cpp
    game/logic/GameLogicSafePosition.cpp
    game/logic/GameLogicSnapshot.cpp
    game/logic/GameLogicSocial.cpp
    game/social/FriendService.cpp
    game/social/FriendDirectory.cpp
    game/social/FriendPush.cpp
    game/logic/GameService.cpp
    ${GAME_TCP_GATEWAY_SRCS}
    game/gateway/conn/GatewayConnRegistry.cpp
    game/gateway/auth/GatewayAuthPolicy.cpp
    game/gateway/conn/GatewayDisconnectAsync.cpp
    runtime/transport/InProcessTransport.cpp
    runtime/transport/TcpReplySink.cpp
    runtime/transport/ReplyStage.cpp
    runtime/outbox/ControlResponseOutbox.cpp
    game/gateway/conn/GatewayConnGuard.cpp
    runtime/transport/GameRequestPlayerId.cpp
    runtime/transport/GameRequestTransport.cpp
    runtime/map/MapLeaseKeeper.cpp
    runtime/map/PlacementRecoveryScheduler.cpp
    runtime/transport/ForwardMetaContext.cpp
    ${COMBAT_RUNTIME_SRCS})
  if(ENABLE_MYSQL)
    list(APPEND SRC_GAME
      game/mail/MailConfig.cpp
      game/mail/MailService.cpp
      game/mail/MailServiceInternal.cpp
      game/mail/MailServiceQuery.cpp
      game/mail/MailServiceFlags.cpp
      game/mail/MailServiceBatch.cpp
      game/mail/MailServiceClaim.cpp
      game/mail/MailServiceSend.cpp
      game/mail/MailExpireScanner.cpp)
  endif()
  message(STATUS "Game protobuf: ${Protobuf_LIBRARIES}")
endif()

set(SRC_REDIS "")
if(ENABLE_GAME_PROTOBUF AND ENABLE_REDIS)
  find_path(HIREDIS_INCLUDE_DIR hiredis/hiredis.h PATHS /usr/include)
  find_library(HIREDIS_LIB NAMES hiredis PATHS /usr/lib64 /usr/lib)
  if(NOT HIREDIS_INCLUDE_DIR OR NOT HIREDIS_LIB)
    message(FATAL_ERROR "ENABLE_REDIS=ON but hiredis not found. Install hiredis-devel.")
  endif()
  list(APPEND SRC_REDIS runtime/map/MapLineView.cpp)
  message(STATUS "Redis: include=${HIREDIS_INCLUDE_DIR} lib=${HIREDIS_LIB}")
endif()

set(SRC_DB "")
if(ENABLE_MYSQL)
  find_path(MYSQL_INCLUDE_DIR mysql/mysql.h
            PATHS /usr/include /usr/local/include /usr/include/mysql)
  find_library(MYSQL_CLIENT_LIB NAMES mysqlclient
                PATHS /usr/lib64/mysql /usr/lib/mysql /usr/lib64 /usr/lib)
  if(NOT MYSQL_INCLUDE_DIR OR NOT MYSQL_CLIENT_LIB)
    message(FATAL_ERROR "ENABLE_MYSQL=ON but mysql client not found.")
  endif()
  list(APPEND SRC_DB db/audit/MetricsDbWriter.cpp db/stores/PlayerItemPersistQueue.cpp
              db/repo/GameDbRepository.cpp db/repo/AsyncMysqlGameDbRepository.cpp
              runtime/discovery/NatsThinClient.cpp)
  message(STATUS "MySQL pool: include=${MYSQL_INCLUDE_DIR} lib=${MYSQL_CLIENT_LIB}")
endif()

set(SRC_BRPC "")
set(BRPC_LINK_LIBS "")
if(ENABLE_BRPC)
  if(NOT ENABLE_GAME_PROTOBUF OR NOT ENABLE_MYSQL)
    message(FATAL_ERROR "ENABLE_BRPC requires ENABLE_GAME_PROTOBUF=ON and ENABLE_MYSQL=ON")
  endif()
  find_path(BRPC_INCLUDE_DIR brpc/server.h PATHS /usr/local/include /usr/include)
  find_library(BRPC_LIB NAMES brpc PATHS /usr/local/lib64 /usr/local/lib /usr/lib64 /usr/lib)
  find_library(GFLAGS_LIB NAMES gflags PATHS /usr/lib64 /usr/lib)
  find_library(LEVELDB_LIB NAMES leveldb PATHS /usr/lib64 /usr/lib)
  find_library(OPENSSL_SSL_LIB NAMES ssl PATHS /usr/lib64 /usr/lib)
  find_library(ZLIB_LIB NAMES z PATHS /usr/lib64 /usr/lib)
  if(NOT BRPC_INCLUDE_DIR OR NOT BRPC_LIB)
    message(FATAL_ERROR "ENABLE_BRPC=ON but brpc not found. Install to /usr/local (libbrpc).")
  endif()
  # 本机 /usr/local/include 里有一份不带 butil 的 brpc 头。deps 路径必须排在它前面。
  include_directories(BEFORE ${BRPC_INCLUDE_DIR})
  list(APPEND SRC_BRPC
    game/mail/brpc/MailBrpcServiceImpl.cpp
    game/mail/brpc/BrpcGameServer.cpp
    runtime/brpc/core/BrpcChannelManager.cpp
    runtime/brpc/core/BrpcTransport.cpp
    runtime/brpc/gamelogic/GameLogicServiceImpl.cpp
    runtime/brpc/gamelogic/GameLogicMigration.cpp
    runtime/brpc/gamelogic/GameLogicDispatch.cpp
    runtime/brpc/gamelogic/GameLogicPlayerBinding.cpp
    runtime/brpc/gamelogic/GameLogicBrpcServer.cpp
    runtime/brpc/global/GlobalServiceForwardServiceImpl.cpp
    runtime/brpc/global/GlobalServiceBrpcServer.cpp
    runtime/brpc/session/AuthServiceImpl.cpp
    runtime/auth/PasswordExec.cpp
    runtime/auth/AuthLoginRateLimit.cpp
    runtime/brpc/session/SessionServiceImpl.cpp
    runtime/brpc/session/SessionServiceScene.cpp
    runtime/brpc/session/SessionServiceRoute.cpp
    runtime/brpc/session/SessionBrpcServer.cpp
    runtime/brpc/session/SessionRpcClient.cpp
    game/gateway/clients/GatewayRpcChannels.cpp
    game/gateway/clients/GatewayAuthClient.cpp
    game/gateway/clients/GatewaySessionClient.cpp
    game/gateway/clients/GatewaySceneClient.cpp
    game/gateway/clients/GatewayLogicClient.cpp
    game/gateway/auth/GatewayLogin.cpp
    game/gateway/auth/GatewayLogout.cpp
    game/gateway/auth/GatewayReconnect.cpp
    runtime/outbox/BotLoginWave.cpp
    runtime/aoi/AoiEvidenceFrame.cpp
    runtime/aoi/AoiEvidenceVisible.cpp
    game/gateway/scene/GatewayEnterMap.cpp
    game/gateway/scene/GatewayEnterMapInternal.cpp
    game/gateway/scene/GatewaySceneActions.cpp
    game/gateway/scene/GatewayPortal.cpp
    game/gateway/push/GatewayPushServer.cpp
    game/gateway/push/GatewayPushClient.cpp
    runtime/brpc/gamelogic/GameLogicPush.cpp
    runtime/outbox/PushAdmit.cpp
    runtime/outbox/ReliableOutbox.cpp
    runtime/aoi/AoiRecipientGate.cpp
    runtime/map/MapLineSync.cpp
    runtime/brpc/gamedb/GameDbServiceImpl.cpp
    runtime/brpc/gamedb/GameDbServiceAssets.cpp
    runtime/brpc/gamedb/GameDbServiceProfiles.cpp
    runtime/brpc/gamedb/GameDbBrpcServer.cpp
    db/repo/BrpcGameDbRepository.cpp
    db/repo/BrpcGameDbAssets.cpp
    db/repo/BrpcGameDbProfiles.cpp
    runtime/discovery/EtcdDiscovery.cpp
    runtime/discovery/IServiceRegistry.cpp
    runtime/discovery/RedisServiceRegistry.cpp
    runtime/health/HealthyLogicOwners.cpp)
  # pthread 必须在静态 libbrpc.a 之后（bfd ld 不会回看已处理的 -lpthread）
  set(BRPC_LINK_LIBS ${BRPC_LIB} ${GFLAGS_LIB} ${LEVELDB_LIB} ${OPENSSL_SSL_LIB} ${ZLIB_LIB} dl ${CMAKE_THREAD_LIBS_INIT})
  message(STATUS "brpc: include=${BRPC_INCLUDE_DIR} lib=${BRPC_LIB}")
endif()

set(SRC_BOOTSTRAP apps/ServerBootstrap.cpp
    apps/admin/AdminHttpUtil.cpp
    apps/admin/ClusterMonitor.cpp
    apps/admin/ClusterMonitorInventory.cpp
    apps/admin/ClusterMonitorScrape.cpp
    apps/admin/GmAdmin.cpp
    apps/admin/AdminHttpRouter.cpp
    apps/admin/MonitorApiRoutes.cpp
    apps/admin/AdminOperations.cpp
    apps/bootstrap/LocalRegistry.cpp
    apps/bootstrap/ConfigKv.cpp
    apps/bootstrap/StartDeps.cpp
    apps/bootstrap/StartRoles.cpp
    apps/bootstrap/PeriodicTasks.cpp
    apps/bootstrap/GameTcpStart.cpp
    apps/bootstrap/GracefulShutdown.cpp
    runtime/health/MaintenanceGate.cpp
    runtime/health/NodeDrainController.cpp runtime/health/LogicFailoverGuard.cpp
    runtime/auth/GmAuditLog.cpp
    game/gateway/conn/GatewayIdentity.cpp game/gateway/auth/GatewayAuthFlow.cpp
    runtime/metrics/PrometheusMetrics.cpp
    runtime/health/HealthDeps.cpp runtime/health/HealthProbe.cpp runtime/transport/RpcWorkerPool.cpp)
set(LUNASERVER_COMMON_SRCS
  ${SRC_LIST1} ${SRC_LIST2} ${SRC_LIST3} ${SRC_LIST4}
  ${SRC_DB} ${SRC_GAME} ${SRC_REDIS} ${SRC_BRPC} ${SRC_BOOTSTRAP})

function(lunaserver_apply_compile_options tgt)
  target_include_directories(${tgt} PRIVATE ${OPENSSL_INCLUDE_DIR} ${JSONCPP_INCLUDE_DIRS})
  if(LUNASERVER_ENABLE_FIXED_ADMIN_PASSWORDS)
    target_compile_definitions(${tgt} PRIVATE LUNASERVER_ENABLE_FIXED_ADMIN_PASSWORDS=1)
  endif()
  if(ENABLE_MYSQL)
    target_compile_definitions(${tgt} PRIVATE WEBSERVER_ENABLE_MYSQL)
    target_include_directories(${tgt} PRIVATE ${MYSQL_INCLUDE_DIR})
  endif()
  if(ENABLE_GAME_PROTOBUF)
    target_compile_definitions(${tgt} PRIVATE WEBSERVER_ENABLE_GAME_PROTOBUF)
    target_include_directories(${tgt} PRIVATE ${Protobuf_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/game)
  endif()
  if(ENABLE_GAME_PROTOBUF AND ENABLE_REDIS)
    target_compile_definitions(${tgt} PRIVATE WEBSERVER_ENABLE_REDIS)
    target_include_directories(${tgt} PRIVATE ${HIREDIS_INCLUDE_DIR})
  endif()
  if(ENABLE_BRPC)
    target_compile_definitions(${tgt} PRIVATE WEBSERVER_ENABLE_BRPC)
    target_include_directories(${tgt} PRIVATE ${BRPC_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/game/mail/brpc
                              ${CMAKE_SOURCE_DIR}/runtime ${CMAKE_SOURCE_DIR}/runtime/brpc
                              ${CMAKE_SOURCE_DIR}/runtime/brpc/core
                              ${CMAKE_SOURCE_DIR}/runtime/brpc/session
                              ${CMAKE_SOURCE_DIR}/runtime/brpc/gamelogic
                              ${CMAKE_SOURCE_DIR}/runtime/brpc/gamedb
                              ${CMAKE_SOURCE_DIR}/runtime/brpc/global
                              ${CMAKE_SOURCE_DIR}/runtime/discovery)
  endif()
endfunction()

function(lunaserver_apply_target_options tgt)
  lunaserver_apply_compile_options(${tgt})
  target_link_libraries(${tgt} ${CMAKE_THREAD_LIBS_INIT} ${JSONCPP_LIBRARIES} ${OPENSSL_CRYPTO_LIB})
  if(ENABLE_MYSQL)
    target_link_libraries(${tgt} ${MYSQL_CLIENT_LIB})
  endif()
  if(ENABLE_GAME_PROTOBUF)
    target_link_libraries(${tgt} ${Protobuf_LIBRARIES})
  endif()
  if(ENABLE_GAME_PROTOBUF AND ENABLE_REDIS)
    target_link_libraries(${tgt} ${HIREDIS_LIB})
  endif()
  if(ENABLE_BRPC)
    target_link_libraries(${tgt} ${BRPC_LINK_LIBS} ${CMAKE_THREAD_LIBS_INIT})
  endif()
endfunction()

set(_LUA_EMBED_SCRIPT "${CMAKE_SOURCE_DIR}/scripts/embed_session_lua.py")
set(_LUA_EMBED_OUTS)
foreach(_lua_spec
    "session|SessionStoreLuaEmbed.h|SESSION_LUA_EMBED_LIST|kLua*.lua"
    "placement|PlacementStoreLuaEmbed.h|PLACEMENT_LUA_EMBED_LIST|kLua*.lua"
    "push|PushReplayLuaEmbed.h|PUSH_LUA_EMBED_LIST|*.lua"
    "gateway|GatewayIdentityLuaEmbed.h|GATEWAY_LUA_EMBED_LIST|*.lua"
    "auth|AuthTokenLuaEmbed.h|AUTH_LUA_EMBED_LIST|*.lua"
    "session_fn|SessionFnLuaEmbed.h|SESSION_FN_LUA_EMBED_LIST|*.lua"
    "session_sweep|SessionSweepLuaEmbed.h|SESSION_SWEEP_LUA_EMBED_LIST|*.lua")
  string(REPLACE "|" ";" _lua_parts "${_lua_spec}")
  list(GET _lua_parts 0 _lua_dir)
  list(GET _lua_parts 1 _lua_out_name)
  list(GET _lua_parts 2 _lua_macro)
  list(GET _lua_parts 3 _lua_glob)
  file(GLOB _lua_files "${CMAKE_SOURCE_DIR}/game/lua/${_lua_dir}/${_lua_glob}")
  set(_lua_out "${CMAKE_BINARY_DIR}/generated/${_lua_out_name}")
  add_custom_command(
    OUTPUT "${_lua_out}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/generated"
    COMMAND python3 "${_LUA_EMBED_SCRIPT}"
            "${CMAKE_SOURCE_DIR}/game/lua/${_lua_dir}" "${_lua_out}" "${_lua_macro}"
    DEPENDS ${_lua_files} "${_LUA_EMBED_SCRIPT}"
    VERBATIM)
  list(APPEND _LUA_EMBED_OUTS "${_lua_out}")
endforeach()
add_custom_target(session_lua_embed DEPENDS ${_LUA_EMBED_OUTS})

include(cmake/LunaModules.cmake)

add_executable(server test/http_server.cpp)
target_link_libraries(server lunaserver_core lunaserver_versioned_runtime)
lunaserver_apply_target_options(server)

if(ENABLE_BRPC)
  add_executable(gateway apps/gateway_main.cpp)
  add_executable(gamelogic apps/gamelogic_main.cpp)
  add_executable(globalservice apps/globalservice_main.cpp)
  add_executable(session apps/session_main.cpp)
  add_executable(gamedb apps/gamedb_main.cpp)
  target_link_libraries(gateway lunaserver_core lunaserver_versioned_runtime)
  target_link_libraries(gamelogic lunaserver_core lunaserver_versioned_runtime)
  target_link_libraries(globalservice lunaserver_core lunaserver_versioned_runtime)
  target_link_libraries(session lunaserver_core lunaserver_versioned_runtime)
  target_link_libraries(gamedb lunaserver_core lunaserver_versioned_runtime)
  lunaserver_apply_target_options(gateway)
  lunaserver_apply_target_options(gamelogic)
  lunaserver_apply_target_options(globalservice)
  lunaserver_apply_target_options(session)
  lunaserver_apply_target_options(gamedb)
endif()

if(ENABLE_BRPC)
  # brpc::Server 等类型 over-aligned，需 -faligned-new
  set_source_files_properties(
    game/mail/brpc/BrpcGameServer.cpp game/mail/brpc/MailBrpcServiceImpl.cpp
    runtime/brpc/gamelogic/GameLogicBrpcServer.cpp
    runtime/brpc/gamelogic/GameLogicServiceImpl.cpp
    runtime/brpc/gamelogic/GameLogicMigration.cpp
    runtime/brpc/gamelogic/GameLogicDispatch.cpp
    runtime/brpc/gamelogic/GameLogicPlayerBinding.cpp
    runtime/brpc/global/GlobalServiceBrpcServer.cpp runtime/brpc/global/GlobalServiceForwardServiceImpl.cpp
    runtime/brpc/core/BrpcTransport.cpp runtime/brpc/core/BrpcChannelManager.cpp
    runtime/brpc/session/SessionBrpcServer.cpp runtime/brpc/session/SessionServiceImpl.cpp
    runtime/brpc/session/SessionServiceScene.cpp runtime/brpc/session/SessionServiceRoute.cpp
    runtime/brpc/session/SessionRpcClient.cpp
    runtime/brpc/session/AuthServiceImpl.cpp
    runtime/auth/AuthTokenStore.cpp
    game/gateway/clients/GatewayRpcChannels.cpp
    game/gateway/clients/GatewayAuthClient.cpp
    game/gateway/clients/GatewaySessionClient.cpp
    game/gateway/clients/GatewaySceneClient.cpp
    game/gateway/clients/GatewayLogicClient.cpp
    game/gateway/auth/GatewayLogin.cpp
    game/gateway/auth/GatewayLogout.cpp
    game/gateway/auth/GatewayReconnect.cpp
    game/gateway/scene/GatewayEnterMap.cpp
    game/gateway/scene/GatewayEnterMapInternal.cpp
    game/gateway/scene/GatewaySceneActions.cpp
    game/gateway/scene/GatewayPortal.cpp
    game/gateway/push/GatewayPushServer.cpp
    game/gateway/push/GatewayPushClient.cpp
    runtime/brpc/gamelogic/GameLogicPush.cpp
    runtime/map/MapLineSync.cpp
    runtime/brpc/gamedb/GameDbBrpcServer.cpp runtime/brpc/gamedb/GameDbServiceImpl.cpp
    runtime/brpc/gamedb/GameDbServiceAssets.cpp
    runtime/brpc/gamedb/GameDbServiceProfiles.cpp
    db/repo/BrpcGameDbRepository.cpp
    db/repo/BrpcGameDbAssets.cpp
    db/repo/BrpcGameDbProfiles.cpp
    apps/ServerBootstrap.cpp
    apps/bootstrap/StartRoles.cpp
    apps/bootstrap/GracefulShutdown.cpp
    apps/bootstrap/ConfigKv.cpp
    apps/bootstrap/LocalRegistry.cpp
    PROPERTIES COMPILE_FLAGS "-faligned-new")
endif()

# 测试、客户端小工具。目标名和编译选项与原先写在本文件里时相同。
function(lunaserver_add_test name srcs libs)
  set(_abs_srcs)
  foreach(_s ${srcs})
    if(IS_ABSOLUTE "${_s}")
      list(APPEND _abs_srcs "${_s}")
    else()
      list(APPEND _abs_srcs "${CMAKE_SOURCE_DIR}/${_s}")
    endif()
  endforeach()
  add_executable(${name} ${_abs_srcs})
  if(NOT "${libs}" STREQUAL "")
    target_link_libraries(${name} ${libs})
  endif()
endfunction()

# 复用静态库 lunaserver_core 的测试目标：生产源码只编译一次，避免测试重复编译与漏链。
function(lunaserver_add_core_test name)
  add_executable(${name} "${CMAKE_SOURCE_DIR}/test/${name}.cpp")
  target_link_libraries(${name} lunaserver_core)
  lunaserver_apply_target_options(${name})
  target_compile_options(${name} PRIVATE -faligned-new)
endfunction()

add_subdirectory(test)

enable_testing()
include(cmake/LunaTargetSettings.cmake)

# 每次 build 时同步到项目根，便于 clangd 默认扫描 ${workspaceFolder}
if(CMAKE_EXPORT_COMPILE_COMMANDS)
  add_custom_target(ide_compile_commands ALL
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${CMAKE_BINARY_DIR}/compile_commands.json"
      "${CMAKE_SOURCE_DIR}/compile_commands.json"
    COMMENT "Sync compile_commands.json to project root for IDE")
endif()
