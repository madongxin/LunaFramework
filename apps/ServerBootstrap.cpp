/**
 * @file ServerBootstrap.cpp
 * @brief RunServer：日志、依赖、角色服务、管理 HTTP、主 EventLoop、优雅退出
 */

#include "ServerBootstrap.h"

#include "bootstrap/AdminHttpRouter.h"
#include "bootstrap/BootstrapState.h"
#include "bootstrap/GameTcpStart.h"
#include "bootstrap/GracefulShutdown.h"
#include "bootstrap/PeriodicTasks.h"
#include "bootstrap/Role.h"
#include "bootstrap/StartDeps.h"
#include "bootstrap/StartRoles.h"

#include "AsyncLogging.h"

#include <atomic>
#include <memory>
#include "BindAddressPolicy.h"
#include "ConfigTableCenter.h"
#include "CrashHandler.h"
#include "EventLoop.h"
#include "FormalMode.h"
#include "GameLogic.h"
#include "GatewayConnRegistry.h"
#include "HealthyLogicOwners.h"
#include "HttpServer.h"
#include "Logging.h"
#include "LogicFailoverGuard.h"
#include "LunaServerPaths.h"
#include "MapRuntime.h"
#include "NodeDrainController.h"
#include "ResourceWatchdog.h"
#include "ServiceHealth.h"

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <sys/stat.h>
#include <thread>

#include "BrpcGameServer.h"
#include "GameTcpGateway.h"
#include "bootstrap/BootstrapEnvConfig.h"

// ---------------------------------------------------------------------------
// 进程级共享状态（管理 HTTP / 日志 / 信号回调需要跨函数可见）
// ---------------------------------------------------------------------------

/** 当前进程角色名，供日志标签与部分路由使用。 */
std::string g_process_role;
/**
 * 玩家 Game TCP 监听端口（仅 gateway/all 有意义）。
 * gamelogic/session/gamedb/globalservice 置 0：这些角色不对客户端开 Game TCP。
 */
int g_game_port = 0;

namespace {

/** 异步日志后端。只在本文件使用。 */
std::unique_ptr<AsyncLogging> g_async_log_owner;
AsyncLogging *g_async_log = nullptr;

void AsyncOutputFunc(const char *msg, int len) {
    if (g_async_log)
        g_async_log->Append(msg, len);
}

void AsyncFlushFunc() {
    if (g_async_log)
        g_async_log->Flush();
}

/**
 * 主线程 EventLoop 指针，仅供信号处理器调用 Quit()。
 * std::signal 回调不能可靠捕获局部引用，故用文件内全局。
 */
EventLoop *g_main_loop = nullptr;
std::atomic<bool> g_config_reload_requested{false};

void RequestDrainAndQuit(int) {
    // 信号处理函数里只写 eventfd。SetDraining 放到循环线程的 hook。
    if (g_main_loop)
        g_main_loop->NotifyQuitFromSignal();
}

void RequestConfigReload(int) {
    // async-signal-safe：仅置原子标志，由主 EventLoop 定时器执行真实重载。
    g_config_reload_requested.store(true, std::memory_order_release);
}

/** 管理 HTTP 绑定地址；默认 loopback。Formal 下拒绝公网/0.0.0.0（除非 ALLOW_PUBLIC_BIND）。 */
bool ResolveAdminHttpBind(std::string *out_bind, std::string *err) {
    std::string http_bind = HttpBindFromEnv();
    if (FormalModeEnabled()) {
        const ListenBindDecision d = EvaluateListenBind(http_bind, true, AllowPublicBindFromEnv());
        if (!d.ok) {
            if (err)
                *err = d.error;
            return false;
        }
    }
    if (out_bind)
        *out_bind = std::move(http_bind);
    return true;
}

/**
 * 管理口 IO 线程数：流量小，2～4 足够；可用 LUNASERVER_HTTP_IO_THREADS 覆盖。
 * 旧逻辑 max(8, ncpu) 对管理口过重。
 */
int AdminHttpIoThreadCount() {
    int threads = 0;
    if (HttpIoThreadsFromEnv(&threads))
        return threads;
    const unsigned ncpu = std::thread::hardware_concurrency();
    const int cores = ncpu > 0 ? static_cast<int>(ncpu) : 2;
    return std::max(2, std::min(4, cores));
}

void StopAsyncLog() {
    if (!g_async_log)
        return;
    // 先停线程，再释放对象。回调指针先摘掉，避免析构期间还有日志进来。
    g_async_log->Stop();
    g_async_log = nullptr;
    g_async_log_owner.reset();
}

}  // namespace

/** 解析 argv 到 opts；见 ServerBootstrap.h 约定。非法端口返回 false。 */
bool ParseLaunchArgs(int argc, char *argv[], LaunchOpts *opts) {
    if (!opts)
        return false;
    auto is_role = [](const char *s) {
        return s && (!strcmp(s, "all") || !strcmp(s, "gateway") || !strcmp(s, "gamelogic") ||
                     !strcmp(s, "globalservice") || !strcmp(s, "session") || !strcmp(s, "gamedb"));
    };
    auto valid_port = [](int p) { return p > 0 && p <= 65535; };

    // force_role：专用二进制入口已钉死角色；否则默认 all，或从 argv[1] 读。
    std::string role = opts->force_role.empty() ? "all" : opts->force_role;
    int port = opts->http_port > 0 ? opts->http_port : 8080;
    int game_port = opts->game_port;
    int logic_port_override = opts->logic_port_override;

    int argi = 1;
    if (opts->force_role.empty()) {
        // 兼容：./server gateway 8080 8081
        if (argc >= 2 && is_role(argv[1])) {
            role = argv[1];
            argi = 2;
        }
    }
    // 下一参数：HTTP 管理口
    if (argi < argc)
        port = std::atoi(argv[argi++]);
    // 再下一参数：按角色解释为 Game TCP 或 brpc listen
    if (argi < argc) {
        if (RoleIn(role, {Role::Gamelogic, Role::Session, Role::GameDb}))
            logic_port_override = std::atoi(argv[argi]);
        else if (ParseRole(role) != Role::GlobalService)
            game_port = std::atoi(argv[argi]);
    } else if (game_port <= 0 && !IsBackendRole(role)) {
        // gateway/all 未显式给 game_port 时：默认 HTTP+1（如 8080 → 8081）
        game_port = port + 1;
    }

    if (!valid_port(port))
        return false;
    if (!IsBackendRole(role) && ParseRole(role) != Role::GlobalService && !valid_port(game_port))
        return false;
    if (RoleIn(role, {Role::Gamelogic, Role::Session, Role::GameDb}) && logic_port_override != -1 &&
        !valid_port(logic_port_override))
        return false;

    opts->role = role;
    opts->http_port = port;
    opts->game_port = game_port;
    opts->logic_port_override = logic_port_override;
    return true;
}

/**
 * 启动顺序（刻意）：
 *   日志 → 角色门禁 → 主 EventLoop/信号 → 依赖 → 角色 brpc
 *   → 周期任务 → Game TCP →（可选）旧 BrpcGameServer
 *   → 管理 HTTP Start → SetReady → loop.Loop() → 优雅退出
 *
 * 管理 HTTP 放在业务就绪之后：启动失败不会空挂管理口线程；
 * accept 本来也要等 Loop，提前 Start 只浪费线程。
 */
int RunServer(const LaunchOpts &launch) {
    LaunchOpts opts = launch;

    // ----- 日志与崩溃栈捕：先落盘，后续启动失败或崩溃也能在 ./log/ 看到 -----
    Logger::setLogLevel(Logger::INFO);
    ::mkdir("./log", 0755);
    luna::CrashHandler::Install(opts.role, "./log");
    const std::string log_path = "./log/" + opts.log_basename + ".log";
    g_async_log_owner = std::make_unique<AsyncLogging>(log_path.c_str());
    g_async_log = g_async_log_owner.get();
    g_async_log->Start();
    Logger::setOutput(AsyncOutputFunc);
    Logger::setFlush(AsyncFlushFunc);

    const std::string &role = opts.role;
    g_process_role = role;
    const int port = opts.http_port;
    int game_port = opts.game_port;
    // 再兜底一次 game_port（ParseLaunchArgs 之后若调用方只填了部分字段）
    if (game_port <= 0 && !IsBackendRole(role))
        game_port = port + 1;
    g_game_port = IsBackendRole(role) ? 0 : game_port;

    SetLogService(role.c_str());
    LOG_INFO << "lunaserver role=" << role << " http=" << port << " game_port=" << g_game_port;
    if (FormalModeEnabled()) {
        // 醒目提示：正式模式 fail-closed，避免误以为本地降级仍可用
        LOG_WARN << "!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!";
        LOG_WARN << " LUNASERVER_FORMAL=1: fail-closed ownership enforced";
        LOG_WARN << " Auth requires GameDB; Register via Auth→GameDB only";
        LOG_WARN << " Admin HTTP disabled unless LUNASERVER_ENABLE_ADMIN=1";
        LOG_WARN << "!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!";
    }
    if (ParseRole(role) == Role::All && FormalModeEnabled()) {
        LOG_WARN << "role=all under FORMAL is for emergency only; prefer multi-process topology";
    }

    // 角色门禁：AOI 回调、Formal 禁非 gamedb 直连 MySQL、健康检查身份、brpc 编译检查
    if (!BootstrapPrepareRole(role, port)) {
        StopAsyncLog();
        return 1;
    }

    // ----- 主 Reactor：管理 HTTP accept、周期任务、信号 Quit 都挂这里 -----
    EventLoop loop;
    loop.SetBeforeQuitHook([] { ServiceHealth::Instance().SetDraining(true); });
    g_main_loop = &loop;
    // 对端半关闭写会触发 SIGPIPE；忽略以免进程被默认行为杀掉
    std::signal(SIGPIPE, SIG_IGN);
    // SIGTERM（stop 脚本 / kill）与 SIGINT（Ctrl+C）：先 draining 再 Quit，避免硬杀
    std::signal(SIGTERM, RequestDrainAndQuit);
    std::signal(SIGINT, RequestDrainAndQuit);
    // SIGHUP：无停服配置表热更新（仅置原子标志，由主循环安全重载）
    std::signal(SIGHUP, RequestConfigReload);

    // 加载策划配置表（若存在 config/tables）
    {
        std::string tables_dir;
        if (const char *env_dir = std::getenv("LUNASERVER_TABLES_DIR")) {
            if (*env_dir)
                tables_dir = env_dir;
        }
        if (tables_dir.empty()) {
            std::string resolved;
            if (LunaServerPaths::ResolveProjectSubdir("config/tables", &resolved))
                tables_dir = std::move(resolved);
            else
                tables_dir = "config/tables";
        }
        std::string cfg_err;
        if (!ConfigTableCenter::Instance().LoadFromDir(tables_dir, &cfg_err)) {
            LOG_WARN << "ConfigTableCenter initial load skipped/failed dir=" << tables_dir
                     << " err=" << cfg_err;
        }
    }

    // 注册 NodeDrain 活跃计数探针与排空通知钩子
    if (HasGameTcp(role)) {
        NodeDrainController::Instance().SetActiveCountFn([]() -> size_t {
            const int64_t n = GatewayConnRegistry::Instance().BoundPlayerCount();
            return n > 0 ? static_cast<size_t>(n) : 0;
        });
    } else if (ParseRole(role) == Role::Gamelogic) {
        NodeDrainController::Instance().SetActiveCountFn([]() -> size_t {
            const int n = MapRuntime::Instance().TotalEntityCount();
            return n > 0 ? static_cast<size_t>(n) : 0;
        });
        NodeDrainController::Instance().SetOnDrainStartFn([](const std::string &why) {
            GameLogic::Instance().FlushAllLastSafe(why.c_str());
        });
    }

    // GameLogic 突然宕机熔断隔离时，主动触发一次防风暴健康实例刷新
    if (HasGameTcp(role) || RoleIn(role, {Role::Session, Role::All})) {
        LogicFailoverGuard::Instance().SetOnQuarantineRefreshFn(
            [](const std::string &dead_id) {
                LOG_WARN << "LogicFailoverGuard triggering immediate owner refresh for dead="
                         << dead_id;
                (void)RefreshHealthyLogicOwners(false);
            });
    }

    loop.RunEvery(1.0, []() {
        if (g_config_reload_requested.exchange(false, std::memory_order_acq_rel)) {
            std::string err;
            if (!ConfigTableCenter::Instance().Reload(&err)) {
                LOG_ERROR << "SIGHUP ConfigTableCenter reload failed: " << err;
            }
        }
    });

    std::unique_ptr<GameTcpGateway> game_tcp_gw;
    // 启动失败：立刻收尾已拉起的 brpc/GameTCP，不 drain 等待
    auto fail_startup = [&](const char *why) {
        LOG_ERROR << "startup failed: " << why;
        BootstrapGracefulShutdown(role, game_tcp_gw, /*drain_sec_override=*/0);
        g_main_loop = nullptr;
        StopAsyncLog();
        return 1;
    };

    // 依赖初始化（Formal 下非 gamedb 会跳过 MySQL 池；Schema 强校验或 Redis 失败则 fail-closed）
    if (!BootstrapInitMysql(&loop, role))
        return fail_startup("MySQL schema");
    if (!BootstrapInitRedis(role))
        return fail_startup("Redis");
    ResourceWatchdog::Instance().StartPeriodic(&loop, 5.0);

    // 按角色启动 brpc 服务端/客户端（Auth、Session、GameLogic、GameDB、Push 等）
    RoleStartOpts role_opts;
    role_opts.role = role;
    role_opts.http_port = port;
    role_opts.game_port = game_port;
    role_opts.logic_port_override = opts.logic_port_override;
    if (BootstrapStartRoleServices(&loop, role_opts) != 0)
        return fail_startup("role brpc/services");

    // 心跳、指标落库、地图租约等周期任务（挂在主 EventLoop；Loop 前只注册）
    BootstrapInstallPeriodicTasks(&loop, role);

    // 仅 gateway/all：对客户端开 ProtoFraming Game TCP（独立线程 + 自己的 EventLoop）
    if (!BootstrapStartGameTcp(role, game_port, port, &game_tcp_gw))
        return fail_startup("Game TCP");

    // 单进程 all：额外尝试拉起邮件等旧 BrpcGameServer（多进程拓扑下各角色已有独立 brpc）
    if (ParseRole(role) == Role::All) {
        if (!BrpcGameServer::Instance().StartFromConfig())
            LOG_WARN << "brpc MailBrpcService disabled (config/brpc.cnf or bind failed)";
    }

    // ----- 管理 HTTP：业务就绪后再绑端口/起 IO，避免失败路径空挂线程 -----
    std::string http_bind;
    std::string http_bind_err;
    if (!ResolveAdminHttpBind(&http_bind, &http_bind_err)) {
        LOG_ERROR << "HTTP admin " << http_bind_err;
        return fail_startup("HTTP admin bind policy");
    }
    const int http_io_threads = AdminHttpIoThreadCount();
    HttpServer admin_http(&loop, http_bind.c_str(), port, true);
    admin_http.SetHttpCallback(HttpResponseCallback);  // /metrics /monitor /live …
    admin_http.SetThreadNums(http_io_threads);
    admin_http.Start();  // 子 IO 线程；accept 仍等下面 loop.Loop()
    LOG_INFO << "HTTP admin bind=" << http_bind << ":" << port << " io_threads=" << http_io_threads
             << " admin_apis=" << (AdminHttpEnabled() ? "on" : "off");

    // ready 放到 Loop 首轮：与 accept/定时器同时生效，避免「ready 但尚未 epoll」窗口
    loop.QueueOneFunc([]() {
        ServiceHealth::Instance().SetReady(true);
        ServiceHealth::Instance().MarkAlive();
        LOG_INFO << "service ready (main loop running)";
    });

    // 进程主 reactor：accept 管理 HTTP、跑定时器；SIGTERM/SIGINT → Quit
    loop.Loop();

    BootstrapGracefulShutdown(role, game_tcp_gw);
    g_main_loop = nullptr;
    StopAsyncLog();
    return 0;
}

int RunRoleMain(int argc, char *argv[], const char *role, const char *log_basename,
                const char *usage) {
    LaunchOpts opts;
    opts.force_role = role;
    opts.log_basename = log_basename;
    if (!ParseLaunchArgs(argc, argv, &opts)) {
        std::fprintf(stderr, usage, argv[0] ? argv[0] : role);
        return 1;
    }
    return RunServer(opts);
}
