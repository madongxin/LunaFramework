/**
 * 启动依赖：角色门禁（PrepareRole）+ MySQL / Redis / RocksDB 初始化。
 * 在主 EventLoop 创建之后、角色 brpc / 管理 HTTP 之前由 RunServer 调用。
 */
#include "bootstrap/StartDeps.h"
#include "bootstrap/Role.h"

#include "AoiEvidence.h"
#include "EventLoop.h"
#include "FormalMode.h"
#include "Logging.h"
#include "ServiceHealth.h"

#include "ConnectionPool.h"
#include "MetricsDbWriter.h"
#include "PlayerItemPersistQueue.h"
#include "PlayerItemStore.h"
#include "PlayerAccountStore.h"
#include "PlayerProfileStore.h"
#include "GameDbAssetStore.h"
#include "GameDbOutbox.h"
#include "MailExpireScanner.h"
#include "MailService.h"
#include "GameLogic.h"
#include "GatewayConnRegistry.h"
#include "MapRuntime.h"
#include "PlacementStore.h"
#include "PushReplayStore.h"
#include "SessionStore.h"
#include "AuthLoginRateLimit.h"
#include "RedisServiceRegistry.h"
#ifdef WEBSERVER_ENABLE_ROCKSDB
#include "DemoKvStore.h"
#endif

#include <cstdlib>
#include <string>

// ---------------------------------------------------------------------------
// BootstrapPrepareRole：AOI 钩子、Formal 禁 MySQL、ServiceHealth、brpc 编译检查
// ---------------------------------------------------------------------------
bool BootstrapPrepareRole(const std::string &role, int http_port) {
    // Gateway：AOI 证据需要 connection→player；从本机 ConnRegistry 查
    if (HasGameTcp(role)) {
        AoiSetConnPlayerFn([](uint64_t conn, uint64_t *player) {
            GatewayConnRegistry::Bind bind;
            if (!GatewayConnRegistry::Instance().FindByConnection(conn, &bind))
                return false;
            if (player)
                *player = bind.player_id;
            return true;
        });
    }
    // GameLogic：判断 viewer 是否仍挂在本机地图运行时
    if (RoleIn(role, {Role::Gamelogic, Role::All})) {
        AoiSetViewerOnlineFn([](uint64_t id, bool *online) {
            IMapRuntime &map_runtime_1 = MapRuntime::Instance();
            if (online)
                *online = map_runtime_1.ViewerConnected(id);
            return true;
        });
    }
    // Formal：好友相关客户端命令默认关闭（走专用策略）
        IGameLogic &game_logic_1 = GameLogic::Instance();
    if (ParseRole(role) == Role::Gamelogic && FormalModeEnabled())
        game_logic_1.SetFriendCommandsEnabled(false);
    // Formal：非 gamedb 禁止初始化连接池，资产经 GameDB brpc
    if (!FormalModeAllowsMysql(role)) {
        ::setenv("LUNASERVER_FORBID_MYSQL", "1", 1);
        ConnectionPool::ForbidInit("formal mode: MySQL only on role=gamedb (use GameDB brpc)");
    }
    // /live /ready 与监控页用的服务名
    ServiceHealth::Instance().Configure(role, role + "-" + std::to_string(http_port));
    return true;
}

// ---------------------------------------------------------------------------
// MySQL：仅 Formal 允许的角色建池上 Store；gamedb 负责账号/资产/邮件过期扫描
// ---------------------------------------------------------------------------
void BootstrapInitMysql(EventLoop *loop, const std::string &role) {
    const bool need_db =
        FormalModeAllowsMysql(role) &&
        RoleIn(role, {Role::All, Role::Gamelogic, Role::GlobalService, Role::GameDb});
    if (FormalModeEnabled() && !FormalModeAllowsMysql(role)) {
        LOG_INFO << "formal mode: skip MySQL pool/stores for role=" << role
                 << " (assets/mail via GameDB)";
    } else if (need_db && ConnectionPool::getconnectionPool()->isInitialized()) {
        if (ParseRole(role) != Role::GameDb)
            MetricsDbWriter::Instance().StartPeriodic(loop, 10.0);
        if (ParseRole(role) != Role::GameDb && ParseRole(role) != Role::GlobalService) {
            PlayerItemStore::Instance().EnsureTable();
            PlayerAccountStore::Instance().EnsureTable();
            PlayerItemPersistQueue::Instance().StartPeriodic(loop, 300.0);
        } else if (ParseRole(role) == Role::GlobalService) {
            PlayerItemStore::Instance().EnsureTable();
        } else if (ParseRole(role) == Role::GameDb) {
            PlayerAccountStore::Instance().EnsureTable();
            PlayerProfileStore::Instance().EnsureTable();
            PlayerItemStore::Instance().EnsureTable();
            GameDbAssetStore::Instance().EnsureTables();
            GameDbOutbox::Instance().EnsureTable();
        }
        if (RoleIn(role, {Role::All, Role::Gamelogic, Role::GameDb})) {
            if (MailService::Instance().Init()) {
                if (RoleIn(role, {Role::All, Role::GameDb}))
                    MailExpireScanner::Instance().StartPeriodic(loop, 0.0);
            } else {
                LOG_WARN << "MailService init failed";
            }
        }
    } else if (need_db) {
        LOG_WARN << "MySQL pool not initialized (config/mysql.cnf)";
    }
}

// ---------------------------------------------------------------------------
// Redis：Session / Placement / PushReplay；可选登录限流与服务发现
// ---------------------------------------------------------------------------
bool BootstrapInitRedis(const std::string &role) {
    const bool need_redis = ParseRole(role) != Role::Unknown;
    if (!need_redis)
        return true;
    ISessionStore &sessions = SessionStore::Instance();
    if (!sessions.InitFromConfig()) {
        // Formal：会话/路由/限流都依赖 Redis，不能带病宣称就绪
        if (FormalModeEnabled()) {
            LOG_ERROR << "formal mode: Redis required for role=" << role
                      << " (config/redis.cnf or connectivity)";
            return false;
        }
        LOG_WARN << "Redis session disabled (config/redis.cnf)";
        return true;
    }
    if (RoleIn(role,
               {Role::All, Role::Session, Role::Gamelogic, Role::GlobalService, Role::Gateway})) {
        IPlacementStore &placement = PlacementStore::Instance();
        ISessionStore &sessions_4 = SessionStore::Instance();
        placement.InitFromSessionPrefix(sessions_4.key_prefix());
    }
    if (ParseRole(role) != Role::Unknown) {
        ISessionStore &sessions_3 = SessionStore::Instance();
        PushReplayStore::Instance().InitFromSessionPrefix(sessions_3.key_prefix());
    }
    ISessionStore &sessions_2 = SessionStore::Instance();
    AuthLoginRateLimit::Instance().Configure(sessions_2.key_prefix());
    ISessionStore &sessions_1 = SessionStore::Instance();
    RedisServiceRegistry::Get().Configure(sessions_1.key_prefix());
    RedisServiceRegistry::Get().InitFromRedisConfig();
    return true;
}

// ---------------------------------------------------------------------------
// RocksDB demo（仅 role=all，默认构建通常关闭 ENABLE_ROCKSDB）
// ---------------------------------------------------------------------------
void BootstrapInitRocksdb(const std::string &role) {
#ifdef WEBSERVER_ENABLE_ROCKSDB
    if (ParseRole(role) == Role::All) {
        if (!DemoKvStore::Instance().InitFromConfig())
            LOG_WARN << "RocksDB demo KV disabled (config/rocksdb.cnf)";
    }
#else
    (void)role;
#endif
}
