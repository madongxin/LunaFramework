/**
 * 按 role 启动 brpc 服务并注册到 Static/Redis/etcd，配置下游地址与 Push。
 * 返回非 0 表示该角色关键服务未能 listen，RunServer 应退出。
 *
 * 分支：session → gamedb → gamelogic → gateway → globalservice（及部分 all 逻辑）。
 */
#include "bootstrap/StartRoles.h"
#include "bootstrap/Role.h"

#include "bootstrap/BootstrapEnvConfig.h"
#include "bootstrap/ConfigKv.h"
#include "bootstrap/LocalRegistry.h"

#include "AdvertiseAddr.h"
#include "EventLoop.h"
#include "FormalMode.h"
#include "LunaServerPaths.h"
#include "Logging.h"

#include "BrpcChannelManager.h"
#include "BrpcGameDbRepository.h"
#include "BrpcTransport.h"
#include "EtcdDiscovery.h"
#include "GameDbBrpcServer.h"
#include "GameLogicBrpcServer.h"
#include "GatewayAuthClients.h"
#include "GatewayConfigPath.h"
#include "GatewayIdentity.h"
#include "GatewayPushClient.h"
#include "GatewayPushServer.h"
#include "GlobalServiceBrpcServer.h"
#include "IServiceRegistry.h"
#include "RedisServiceRegistry.h"
#include "SessionBrpcServer.h"
#include "SessionRpcClient.h"
#include "MapInstanceRegistry.h"
#include "MailExpireScanner.h"
#include "MailService.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>


// ---------------------------------------------------------------------------
// 入口：可选 etcd，再按 role 分支
// ---------------------------------------------------------------------------
namespace {

constexpr int kRegistryTtlSec = 30;
constexpr const char kWildcardListenFmt[] = "0.0.0.0:%d";
constexpr double kGatewayClaimRenewSec = 30.0;

std::string ReadAddrsWithFallback(const char *key, const char *cnf_path) {
    std::string value = GatewayConfigPath::ReadValue(key);
    if (value.empty())
        value = LoadProjectCnfValue(cnf_path, key);
    return value;
}

struct RoleRegistrySpec {
    const char *service = "";
    std::string instance_id;
    std::string address;
    int port = 0;
    bool baidu_std = false;
    bool use_redis = true;
    bool etcd_first = false;
};

bool RegisterRoleInstance(const RoleRegistrySpec &spec) {
    IServiceRegistry::ServiceInstance inst;
    inst.service = spec.service;
    inst.instance_id = spec.instance_id;
    inst.address = spec.address;
    inst.port = spec.port;
    inst.status = "UP";
    if (spec.baidu_std)
        inst.protocol = "baidu_std";
    auto reg_static = [&]() {
        if (StaticServiceRegistry::Get().RegisterInstance(inst, kRegistryTtlSec)) {
            LocalRegistry::Track(spec.service, spec.instance_id, kRegistryTtlSec);
            return true;
        }
        return false;
    };
    auto reg_redis = [&]() {
        if (spec.use_redis && RedisServiceRegistry::Get().ready())
            RedisServiceRegistry::Get().RegisterInstance(inst, kRegistryTtlSec);
    };
    auto reg_etcd = [&]() {
        if (EtcdDiscovery::Instance().enabled())
            EtcdDiscovery::Instance().Register(spec.service, spec.instance_id, spec.address,
                                               kRegistryTtlSec);
    };
    bool static_ok = false;
    if (spec.etcd_first) {
        reg_etcd();
        static_ok = reg_static();
        reg_redis();
    } else {
        static_ok = reg_static();
        reg_redis();
        reg_etcd();
    }
    return static_ok;
}

std::string JoinIdEqAddr(const std::vector<std::string> &ids, const std::vector<std::string> &addrs) {
    std::string key;
    for (size_t i = 0; i < addrs.size(); ++i) {
        if (i)
            key.push_back('|');
        key += (i < ids.size() ? ids[i] : "") + "=" + addrs[i];
    }
    return key;
}

std::string JoinPlainAddrs(const std::vector<std::string> &addrs) {
    std::string key;
    for (size_t i = 0; i < addrs.size(); ++i) {
        if (i)
            key.push_back('|');
        key += addrs[i];
    }
    return key;
}

std::string LogicDiscoveryKey(const std::vector<std::string> &ids,
                              const std::vector<std::string> &addrs) {
    return JoinIdEqAddr(ids, addrs);
}

std::string SessionDiscoveryKey(const std::vector<std::string> &ids,
                                const std::vector<std::string> &addrs) {
    return JoinIdEqAddr(ids, addrs);
}

std::string GamedbDiscoveryKey(const std::vector<std::string> &addrs) {
    return JoinPlainAddrs(addrs);
}

int StartRoleSession(EventLoop *loop, const RoleStartOpts &opts) {
    const int logic_port_override = opts.logic_port_override;
    (void)loop;

        if (logic_port_override > 0) {
            char buf[64];
            snprintf(buf, sizeof(buf), kWildcardListenFmt, logic_port_override);
            if (!SessionBrpcServer::Instance().Start(buf, 30)) {
                LOG_ERROR << "SessionBrpcServer start failed";
                return 1;
            }
        } else if (!SessionBrpcServer::Instance().StartFromConfig()) {
            LOG_ERROR << "SessionBrpcServer start failed";
            return 1;
        }
        const std::string listen = SessionBrpcServer::Instance().listen_addr();
        const int brpc_port = PortFromHostPort(listen);
        const std::string sid =
            LocalRegistry::ResolveInstanceId("session", brpc_port > 0 ? brpc_port : logic_port_override, nullptr);
        const std::string adv = AdvertiseFromListen(listen);
        RoleRegistrySpec spec;
        spec.service = "session";
        spec.instance_id = sid;
        spec.address = adv;
        spec.port = brpc_port;
        spec.baidu_std = true;
        if (RegisterRoleInstance(spec))
            LOG_INFO << "session registered id=" << sid << " advertise=" << adv;
        ApplyGatewayPushAddrsFromConfig();
        {
            std::string gamedb_addr = ReadAddrsWithFallback("gamedb_addrs", "config/session.cnf");
            if (!gamedb_addr.empty())
                BrpcGameDbRepository::Instance().Init(SplitAddrList(gamedb_addr));
        }
        LOG_INFO << "role=session listen=" << listen << " instance_id=" << sid;
    return 0;
}

// ----- gamedb：GameDB brpc + MySQL 资产面 -----
int StartRoleGamedb(EventLoop *loop, const RoleStartOpts &opts) {
    const int logic_port_override = opts.logic_port_override;
    (void)loop;

        if (logic_port_override > 0) {
            char buf[64];
            snprintf(buf, sizeof(buf), kWildcardListenFmt, logic_port_override);
            if (!GameDbBrpcServer::Instance().Start(buf, 30)) {
                LOG_ERROR << "GameDbBrpcServer start failed";
                return 1;
            }
        } else if (!GameDbBrpcServer::Instance().StartFromConfig()) {
            LOG_ERROR << "GameDbBrpcServer start failed";
            return 1;
        }
        const std::string listen = GameDbBrpcServer::Instance().listen_addr();
        const int brpc_port = PortFromHostPort(listen);
        const char *fb =
            (logic_port_override == 8501 || logic_port_override <= 0) ? "gamedb-0" : "gamedb-1";
        const std::string gid = LocalRegistry::ResolveInstanceId("gamedb", brpc_port, fb);
        const std::string adv = AdvertiseFromListen(listen);
        RoleRegistrySpec spec;
        spec.service = "gamedb";
        spec.instance_id = gid;
        spec.address = adv;
        spec.port = brpc_port;
        RegisterRoleInstance(spec);
        {
            std::string session_addr = ReadAddrsWithFallback("session_addrs", "config/gamelogic.cnf");
            if (!session_addr.empty())
                SessionRpcClient::Instance().Init(session_addr);
        }
        ApplyGatewayPushAddrsFromConfig();
        LOG_INFO << "role=gamedb listen=" << listen << " instance_id=" << gid
                 << " advertise=" << adv;
    return 0;
}

// ----- gamelogic：玩法 brpc、地图租约、下游 gamedb/session/push -----
int StartRoleGamelogic(EventLoop *loop, const RoleStartOpts &opts) {
    const int logic_port_override = opts.logic_port_override;
    (void)loop;

        std::string listen = "127.0.0.1:8201";
        if (logic_port_override > 0) {
            char buf[64];
            snprintf(buf, sizeof(buf), "127.0.0.1:%d", logic_port_override);
            listen = buf;
        }
        if (logic_port_override > 0) {
            // 必须尊重 LUNASERVER_INSTANCE_ID（start_formal/e2e 高端口 ≠ 8201）
            const char *fb = (logic_port_override == 8201) ? "gl-0" : "gl-1";
            const std::string iid =
                LocalRegistry::ResolveInstanceId("gl", logic_port_override, fb);
            MapInstanceRegistry::Instance().SetLocalInstanceId(iid);
            if (FormalModeEnabled())
                MapInstanceRegistry::Instance().SetRequireLease(true);
            LOG_INFO << "gamelogic local instance_id=" << iid
                     << " listen_override=" << logic_port_override
                     << " require_lease=" << MapInstanceRegistry::Instance().require_lease();
            GameLogicBrpcServer::Instance().LoadMapRuntimeFromConfig();
            if (!GameLogicBrpcServer::Instance().Start(listen, 30)) {
                LOG_ERROR << "GameLogicBrpcServer start failed";
                return 1;
            }
        } else if (!GameLogicBrpcServer::Instance().StartFromConfig()) {
            LOG_ERROR << "GameLogicBrpcServer start failed";
            return 1;
        }
        {
            std::string session_addr = ReadAddrsWithFallback("session_addrs", "config/gamelogic.cnf");
            if (!session_addr.empty())
                SessionRpcClient::Instance().Init(session_addr);
            std::string gamedb_addr = ReadAddrsWithFallback("gamedb_addrs", "config/gamelogic.cnf");
            if (!gamedb_addr.empty()) {
                auto addrs = SplitAddrList(gamedb_addr);
                BrpcGameDbRepository::Instance().Init(addrs);
            }
            ApplyGatewayPushAddrsFromConfig();
            std::string logic_listen = GameLogicBrpcServer::Instance().listen_addr();
            const std::string lid = MapInstanceRegistry::Instance().local_instance_id();
            const std::string adv = AdvertiseFromListen(logic_listen);
            RoleRegistrySpec spec;
            spec.service = "gamelogic";
            spec.instance_id = lid.empty() ? LocalRegistry::ResolveInstanceId("gl", PortFromHostPort(logic_listen),
                                                                "gl-0")
                                           : lid;
            spec.address = adv;
            spec.port = PortFromHostPort(logic_listen);
            RegisterRoleInstance(spec);
            LOG_INFO << "gamelogic registered id=" << spec.instance_id << " advertise=" << adv;
        }
    return 0;
}

void ScheduleGatewayDiscovery(EventLoop *loop, int timeout_ms) {
    // 进程内 lease 续租 + 可选 cnf 热加载（无 etcd v3 时的动态发现降级）
        const double poll_sec = DiscoveryPollSecFromEnv();
        loop->RunEvery(poll_sec, []() {
            LocalRegistry::RenewAll();
        });
        loop->RunEvery(poll_sec, [timeout_ms]() {
            static std::string last_logic;
            static std::string last_sess;
            static std::string last_gamedb;
            std::vector<std::string> logic_addrs, logic_ids, globalservice_addrs, sess_addrs, sess_ids;
            int to = timeout_ms;
            // Redis 动态发现优先；失败再回落 cnf（空发现不覆盖健康 Channel）
            std::vector<IServiceRegistry::ServiceInstance> redis_logic;
            if (RedisServiceRegistry::Get().ready() &&
                RedisServiceRegistry::Get().Discover("gamelogic", &redis_logic) &&
                !redis_logic.empty()) {
                logic_addrs.clear();
                logic_ids.clear();
                for (const auto &i : redis_logic) {
                    logic_addrs.push_back(i.address);
                    logic_ids.push_back(i.instance_id);
                }
            } else if (!GatewayConfigPath::Load(&logic_addrs, &logic_ids, &globalservice_addrs, &to)) {
                return;
            }
            const std::string logic_key = LogicDiscoveryKey(logic_ids, logic_addrs);
            if (!logic_addrs.empty() && logic_key != last_logic) {
                StaticServiceRegistry::Get().SetStaticAddrs("gamelogic", logic_addrs, logic_ids);
                BrpcChannelManager::Instance().ApplySnapshot(logic_addrs, logic_ids);
                GatewayAuthClients::Instance().InitLogicChannels(logic_addrs, logic_ids, to);
                last_logic = logic_key;
                LOG_INFO << "discovery ApplySnapshot gamelogic n=" << logic_addrs.size();
            }
            std::vector<IServiceRegistry::ServiceInstance> redis_sess;
            if (RedisServiceRegistry::Get().ready() &&
                RedisServiceRegistry::Get().Discover("session", &redis_sess) &&
                !redis_sess.empty()) {
                sess_addrs.clear();
                sess_ids.clear();
                for (const auto &i : redis_sess) {
                    sess_addrs.push_back(i.address);
                    sess_ids.push_back(i.instance_id);
                }
            }
            // 与静态 cnf 求并集：避免 Redis 注册滞后时把双 Session 收成单点
            {
                std::vector<std::string> static_addrs, static_ids;
                GatewayConfigPath::SplitCsv(GatewayConfigPath::ReadValue("session_addrs"),
                                            &static_addrs);
                GatewayConfigPath::SplitCsv(GatewayConfigPath::ReadValue("session_instance_ids"),
                                            &static_ids);
                for (size_t i = 0; i < static_addrs.size(); ++i) {
                    bool found = false;
                    for (const auto &a : sess_addrs) {
                        if (a == static_addrs[i]) {
                            found = true;
                            break;
                        }
                    }
                    if (!found && !static_addrs[i].empty()) {
                        sess_addrs.push_back(static_addrs[i]);
                        if (i < static_ids.size())
                            sess_ids.push_back(static_ids[i]);
                    }
                }
                if (sess_addrs.empty()) {
                    sess_addrs = std::move(static_addrs);
                    sess_ids = std::move(static_ids);
                }
            }
            const std::string sess_key = SessionDiscoveryKey(sess_ids, sess_addrs);
            if (!sess_addrs.empty() && sess_key != last_sess) {
                StaticServiceRegistry::Get().SetStaticAddrs("session", sess_addrs, sess_ids);
                SessionRpcClient::Instance().Init(sess_addrs, to);
                GatewayAuthClients::Instance().InitAuthSession(sess_addrs, to);
                last_sess = sess_key;
            }
            std::vector<std::string> gdb_addrs;
            std::vector<IServiceRegistry::ServiceInstance> redis_gdb;
            if (RedisServiceRegistry::Get().ready() &&
                RedisServiceRegistry::Get().Discover("gamedb", &redis_gdb) &&
                !redis_gdb.empty()) {
                for (const auto &i : redis_gdb)
                    gdb_addrs.push_back(i.address);
            } else {
                std::string gc = GatewayConfigPath::ReadValue("gamedb_addrs");
                GatewayConfigPath::SplitCsv(gc, &gdb_addrs);
            }
            const std::string gdb_key = GamedbDiscoveryKey(gdb_addrs);
            if (!gdb_addrs.empty() && gdb_key != last_gamedb) {
                BrpcGameDbRepository::Instance().ApplySnapshot(gdb_addrs);
                last_gamedb = gdb_key;
            }
        });

}

// ----- gateway：Push 服务端 + Auth/Session/Logic 客户端编排 -----
int StartRoleGateway(EventLoop *loop, const RoleStartOpts &opts) {
    const int port = opts.http_port;
    const int game_port = opts.game_port;
    
        std::vector<std::string> addrs;
        std::vector<std::string> ids;
        std::vector<std::string> globalservice_addrs;
        int timeout_ms = 3000;
        if (!GatewayConfigPath::Load(&addrs, &ids, &globalservice_addrs, &timeout_ms)) {
            addrs = {"127.0.0.1:8201"};
            ids = {"gl-0"};
            globalservice_addrs = {"127.0.0.1:8301"};
            LOG_WARN << "gateway.cnf missing, default logic+globalservice addrs";
        }
        std::vector<std::string> session_addrs;
        std::vector<std::string> session_ids;
        {
            std::string session_csv = GatewayConfigPath::ReadValue("session_addrs");
            GatewayConfigPath::SplitCsv(session_csv, &session_addrs);
            std::string sid_csv = GatewayConfigPath::ReadValue("session_instance_ids");
            GatewayConfigPath::SplitCsv(sid_csv, &session_ids);
        }
        // 遗留 etcd v2：仅在显式开启时合并发现结果（不得截首地址）
        if (EtcdDiscovery::Instance().enabled()) {
            std::vector<std::string> discovered;
            if (EtcdDiscovery::Instance().Discover("gamelogic", &discovered) && !discovered.empty()) {
                addrs = discovered;
                LOG_WARN << "legacy etcd v2 gamelogic addrs=" << addrs.size();
            }
            if (EtcdDiscovery::Instance().Discover("globalservice", &discovered) && !discovered.empty()) {
                globalservice_addrs = discovered;
                LOG_WARN << "legacy etcd v2 globalservice addrs=" << globalservice_addrs.size();
            }
            if (EtcdDiscovery::Instance().Discover("session", &discovered) && !discovered.empty()) {
                session_addrs = discovered;
                LOG_WARN << "legacy etcd v2 session addrs=" << session_addrs.size();
            }
        }
        if (!BrpcTransport::Instance().EnsureStarted(addrs, ids, globalservice_addrs, timeout_ms)) {
            LOG_ERROR << "BrpcTransport init failed";
            return 1;
        }
        if (!session_addrs.empty()) {
            SessionRpcClient::Instance().Init(session_addrs, timeout_ms);
            GatewayAuthClients::Instance().InitAuthSession(session_addrs, timeout_ms);
        } else {
            LOG_INFO << "session_addrs empty; gateway uses local SessionStore";
        }
        // Auth/Session 编排客户端 + Logic Bind/Dispatch Channel（复用，非逐请求创建）
        {
            GatewayAuthClients::Instance().InitLogicChannels(addrs, ids, timeout_ms);
            StaticServiceRegistry::Get().SetStaticAddrs("gamelogic", addrs, ids);
            StaticServiceRegistry::Get().SetStaticAddrs("session", session_addrs, session_ids);
            StaticServiceRegistry::Get().SetStaticAddrs("globalservice", globalservice_addrs);
        }
        // 统一 GatewayInstanceId（GameTCP / Push / Session 绑定共用）
        {
            std::string id_err;
            if (!GatewayIdentity::Instance().Resolve(&id_err)) {
                LOG_ERROR << "GatewayIdentity resolve failed: " << id_err;
                return 1;
            }
            if (!GatewayIdentity::Instance().ClaimOrFail(&id_err)) {
                LOG_ERROR << "GatewayIdentity claim failed: " << id_err;
                return 1;
            }
            // claim TTL=120s；周期续租，避免 Session 误判 Gateway 已死而清 ONLINE。
            loop->RunEvery(kGatewayClaimRenewSec, []() {
                if (!GatewayIdentity::Instance().RenewClaim())
                    LOG_WARN << "GatewayIdentity RenewClaim failed";
            });
        }
        const std::string &gw_id = GatewayIdentity::Instance().id();
        // GatewayPush 内网口：listen 与 advertise 分离；身份用 gw_id 而非端口拼接
        {
            const int push_port = (game_port > 0 ? game_port : port) + 100;
            char listen_buf[64];
            snprintf(listen_buf, sizeof(listen_buf), kWildcardListenFmt, push_port);
            GatewayPushServer::Instance().set_gateway_instance_id(gw_id);
            if (!GatewayPushServer::Instance().Start(listen_buf)) {
                LOG_ERROR << "GatewayPushServer start failed " << listen_buf;
                // Formal：Push 是 Logic→Gateway 必经通道，失败不得继续宣称就绪
                if (FormalModeEnabled())
                    return 1;
            }
            const std::string adv = MakeAdvertiseAddr(push_port);
            RoleRegistrySpec spec;
            spec.service = "gateway_push";
            spec.instance_id = gw_id;
            spec.address = adv;
            spec.port = push_port;
            spec.etcd_first = true;
            RegisterRoleInstance(spec);
            GatewayPushClient::Instance().SetGatewayPushAddr(gw_id, adv);
        }
        {
            const int gp = game_port > 0 ? game_port : port;
            const std::string adv = MakeAdvertiseAddr(gp);
            RoleRegistrySpec spec;
            spec.service = "gateway";
            spec.instance_id = gw_id;
            spec.address = adv;
            spec.port = gp;
            RegisterRoleInstance(spec);
        }
        ScheduleGatewayDiscovery(loop, timeout_ms);
    return 0;
}

int StartRoleGlobalservice(EventLoop *loop, const RoleStartOpts &opts) {
        {
            std::string gamedb_addr = ReadAddrsWithFallback("gamedb_addrs", "config/globalservice.cnf");
            if (!gamedb_addr.empty()) {
                auto addrs = SplitAddrList(gamedb_addr);
                BrpcGameDbRepository::Instance().Init(addrs);
            }
        }
        ApplyGatewayPushAddrsFromConfig();
        if (MailService::Instance().Init())
            MailExpireScanner::Instance().StartPeriodic(loop, 0.0);
        else
            LOG_WARN << "MailService init failed";
        if (!GlobalServiceBrpcServer::Instance().StartFromConfig()) {
            LOG_ERROR << "GlobalServiceBrpcServer start failed";
            return 1;
        }
        const std::string listen = GlobalServiceBrpcServer::Instance().listen_addr();
        const std::string wid =
            LocalRegistry::ResolveInstanceId("globalservice", PortFromHostPort(listen), "globalservice-1");
        const std::string adv = AdvertiseFromListen(listen);
        RoleRegistrySpec spec;
        spec.service = "globalservice";
        spec.instance_id = wid;
        spec.address = adv;
        spec.port = PortFromHostPort(listen);
        spec.use_redis = false;
        RegisterRoleInstance(spec);
        LOG_INFO << "role=globalservice listen=" << listen << " instance_id=" << wid
                 << " advertise=" << adv;
    return 0;
}

}  // namespace

int BootstrapStartRoleServices(EventLoop *loop, const RoleStartOpts &opts) {
    const std::string &role = opts.role;

    {
        const std::string etcd = GatewayConfigPath::ReadValue("etcd_endpoints");
        if (!etcd.empty())
            EtcdDiscovery::Instance().Configure(etcd);  // 默认 no-op；需 LUNASERVER_ENABLE_ETCD_V2=1
        else
            LOG_INFO << "etcd_endpoints empty; using static *_addrs + brpc list:// naming";
    }

    switch (ParseRole(role)) {
    case Role::Session:
        return StartRoleSession(loop, opts);
    case Role::GameDb:
        return StartRoleGamedb(loop, opts);
    case Role::Gamelogic:
        return StartRoleGamelogic(loop, opts);
    case Role::Gateway:
        return StartRoleGateway(loop, opts);
    case Role::GlobalService:
        return StartRoleGlobalservice(loop, opts);
    case Role::All: {
        // 单进程调试：brpc 由各子系统按需拉起（Game TCP / BrpcGameServer）；不走多进程注册表
        LOG_INFO << "role=all: skip dedicated brpc role branch (in-process / optional BrpcGameServer)";
        return 0;
    }
    case Role::Unknown:
        break;
    }
    LOG_ERROR << "unknown role=" << role;
    return 1;
}
