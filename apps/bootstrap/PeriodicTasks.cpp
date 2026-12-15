/**
 * @file PeriodicTasks.cpp
 * @brief 按角色向主 EventLoop 注册周期任务。
 *
 * session / gamelogic / globalservice / gamedb：本地注册表续租。
 * session / gateway / all：健康 GameLogic Owner 刷新。
 * gamelogic / globalservice / gamedb / session / all：gateway_push 地址刷新。
 * gamelogic / all：地图租约、呈现推进、断线清扫、MapLineSync。
 * session / all：空线回收与 Session 清扫（leader）；实验开关打开时才装 Placement 自动恢复。
 * gamedb / all：outbox 积压与好友申请过期。
 * 所有角色：EventLoop 心跳、包耗时窗口、健康探针。
 * Session 不装 MapLineSync，分线推送只在 GameLogic。
 */
#include "bootstrap/PeriodicTasks.h"
#include "bootstrap/Role.h"

#include "bootstrap/BootstrapEnvConfig.h"
#include "bootstrap/LocalRegistry.h"

#include "ProcessEnvConfig.h"

#include "EventLoop.h"
#include "FormalMode.h"
#include "HealthProbe.h"
#include "Logging.h"
#include "OpsMetrics.h"
#include "PacketTiming.h"
#include "ServiceHealth.h"

#include "GatewayPushClient.h"
#include "IServiceRegistry.h"
#include "RedisServiceRegistry.h"
#include "HealthyLogicOwners.h"
#include "GameLogic.h"
#include "MapCatalog.h"
#include "MapLeaseKeeper.h"
#include "MapLineSync.h"
#include "PlacementRecoveryScheduler.h"
#include "PlacementStore.h"
#include "AuthServiceImpl.h"
#include "SessionRpcClient.h"
#include "SessionStore.h"
#include "GameDbOutbox.h"
#include "FriendStore.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <string>
#include <vector>

namespace {
constexpr double kRegistryRenewSec = 5.0;
constexpr double kOwnerRefreshSec = 5.0;
constexpr double kPushDiscoverSec = 5.0;
constexpr double kPresentAdvanceSec = 0.2;
constexpr double kDisconnectSweepSec = 5.0;
constexpr double kAliveSec = 1.0;
constexpr double kPacketWindowSec = 10.0;
constexpr double kHealthProbeSec = 2.0;
constexpr double kOutboxBacklogSec = 5.0;
constexpr double kOutboxPurgeSec = 300.0;
constexpr double kFriendExpireSec = 60.0;
}  // namespace

// ---------------------------------------------------------------------------
// 入口：按 role 条件安装 RunEvery；具体间隔见各分支
//
// RunEvery 的注册顺序就是 Loop 里的触发顺序，不能随意调整。
// MapLineSync::Install() 在 Session 块之后、Placement 自动恢复之前，依赖这个顺序。
// Session 不装 MapLineSync：Park/Resume 风暴下会按在线人数推送，把 Session CPU 打满，
// 拖死 MarkDisconnected，留下 ONLINE 和分线幽灵。分线推送只由 GameLogic 负责。
// ---------------------------------------------------------------------------
void BootstrapInstallPeriodicTasks(EventLoop *loop, const std::string &role) {
    // 非 gateway 角色：进程内注册续租 + Redis 发现续租
    if (IsBackendRole(role)) {
        loop->RunEvery(kRegistryRenewSec, []() { LocalRegistry::RenewAll(); });
    }
    // Session / Gateway：动态刷新健康 GameLogic Owner 列表
    if (RoleIn(role, {Role::Session, Role::Gateway, Role::All})) {
        if (RedisServiceRegistry::Get().ready())
            RefreshHealthyLogicOwners(true);
        loop->RunEvery(kOwnerRefreshSec, []() {
            if (!RedisServiceRegistry::Get().ready())
                return;
            RefreshHealthyLogicOwners(true);
        });
    }
    // GameLogic / GlobalService / GameDB / Session：Push 与 KickConnection 都走 gateway_push
    if (RoleIn(role,
               {Role::Gamelogic, Role::GlobalService, Role::GameDb, Role::Session, Role::All})) {
        loop->RunEvery(kPushDiscoverSec, []() {
            if (!RedisServiceRegistry::Get().ready())
                return;
            std::vector<IServiceRegistry::ServiceInstance> insts;
            if (!RedisServiceRegistry::Get().Discover("gateway_push", &insts) || insts.empty())
                return;
            for (const auto &i : insts) {
                if (!i.instance_id.empty() && !i.address.empty())
                    GatewayPushClient::Instance().SetGatewayPushAddr(i.instance_id, i.address);
            }
        });
    }
    // GameLogic：Owner lease 续租（默认 lease/3，至少 5s）
    if (RoleIn(role, {Role::Gamelogic, Role::All})) {
        uint32_t lease_sec = 30;
        if (PlacementStore::Instance().Available())
            lease_sec = static_cast<uint32_t>(PlacementStore::Instance().default_lease_sec());
        MapLeaseKeeper::Instance().SetLeaseSec(lease_sec);
        MapLeaseKeeper::Instance().SetRemoteHeartbeat(
            []() { return SessionRpcClient::Instance().ready(); },
            [](uint64_t map_id, const std::string &owner, uint64_t epoch,
               uint32_t lease_s, int64_t *until) {
                return SessionRpcClient::Instance().HeartbeatOwner(map_id, owner, epoch,
                                                                   lease_s, until);
            });
        const double hb = std::max(5.0, static_cast<double>(lease_sec) / 3.0);
        loop->RunEvery(hb, []() { MapLeaseKeeper::Instance().Tick(); });
        loop->RunEvery(kPresentAdvanceSec, []() {
            GameLogic::Instance().AdvancePresentedMotion();
            GameLogic::Instance().TickCombat();
        });
        loop->RunEvery(kDisconnectSweepSec, []() {
            GameLogic::Instance().SweepDisconnected();
        });
        LOG_INFO << "MapLeaseKeeper interval_sec=" << hb << " lease_sec=" << lease_sec;
    }
    // Session：空线/空本回收（正式常开；与实验热迁恢复解耦）
    if (RunsSessionSweep(role)) {
        std::string map_err;
        if (!MapCatalog::Instance().EnsureDefault(&map_err))
            LOG_WARN << "MapCatalog load on session: " << map_err;
        // 故意不在 Session 安装 MapLineSync：Park/Resume 风暴下会 O(occupants) PushBatch
        // 把 Session CPU 打满（本轮压测 sess ~100%），拖死 MarkDisconnected → ONLINE/分线幽灵。
        // 分线推送只由 GameLogic 侧 MapLineSync 负责。
        if (const char *pfx = RedisPrefixEnvRaw())
            PlacementRecoveryScheduler::Instance().SetKeyPrefix(pfx);
        // 双 Session 时仅 leader 跑 idle/grace/orphan 清扫，避免双倍 Redis 扫描。
        // leader：role=all，或 LUNASERVER_SESSION_SWEEP=1，或 instance_id 缺省/sess-0。
        bool session_sweep_leader = ParseRole(role) == Role::All;
        bool sweep_forced = false;
        if (SessionSweepForceFromEnv(&sweep_forced)) {
            session_sweep_leader = sweep_forced;
        } else if (!session_sweep_leader) {
            const char *iid = InstanceIdEnvRaw();
            session_sweep_leader =
                (iid == nullptr || iid[0] == '\0' || std::string(iid) == "sess-0");
        }
        if (session_sweep_leader) {
            const double iv = PlacementIdleIntervalSec();
            loop->RunEvery(iv, []() {
                static int sweep_tick = 0;
                ++sweep_tick;
                std::vector<uint64_t> closed;
                if (PlacementStore::Instance().CloseIdleInstances(0, 64, &closed) &&
                    !closed.empty())
                    LOG_INFO << "PlacementIdleCloser: closed idle maps n=" << closed.size();
                const size_t expired = SessionStore::Instance().ExpireDueDisconnected(100);
                const size_t aborted = SessionStore::Instance().ExpireDueTransfers(100);
                if (aborted > 0)
                    LOG_WARN << "SessionTransferSweeper: aborted n=" << aborted;
                if (expired > 0)
                    LOG_INFO << "SessionGraceSweeper: expired n=" << expired;
                // Gateway 进程被杀且 claim 过期后：清幽灵 ONLINE + 分线占位。
                const size_t gw_orphans =
                    SessionStore::Instance().ExpireOnlineMissingGatewayClaim(100);
                if (gw_orphans > 0)
                    LOG_INFO << "SessionGwClaimSweeper: expired n=" << gw_orphans;
                const size_t orphans = SessionStore::Instance().ReclaimOrphanMapReservations(64);
                if (orphans > 0)
                    LOG_INFO << "PlacementOrphanReclaim: released n=" << orphans;
                // occ 对账较重：每 3 个 tick（默认 ~15s）跑一次，避免与 MarkDisconnected 抢 Redis。
                if (sweep_tick % 3 == 0) {
                    const size_t ghost_occ =
                        SessionStore::Instance().ReconcileGhostMapOccupancy(64);
                    if (ghost_occ > 0)
                        LOG_INFO << "PlacementOccReconcile: parked ghost n=" << ghost_occ;
                }
            });
            LOG_INFO << "PlacementIdleCloser interval_sec=" << iv << " leader=1";
        } else {
            LOG_INFO << "PlacementIdleCloser skipped (non-leader session)";
        }
    }
    if (RoleIn(role, {Role::Gamelogic, Role::All})) {
        MapLineSync::Install();
    }
    // Session：Placement 自动恢复（experimental；正式稳定版默认关闭）
    if (RunsSessionSweep(role) &&
        ExperimentalFeatureEnabled("LUNASERVER_EXPERIMENTAL_PLACEMENT_RECOVERY")) {
        if (const char *env = InstanceIdEnvRaw())
            PlacementRecoveryScheduler::Instance().SetInstanceId(env);
        if (const char *pfx = RedisPrefixEnvRaw())
            PlacementRecoveryScheduler::Instance().SetKeyPrefix(pfx);
        size_t scan_n = 0;
        if (PlacementScanCountFromEnv(&scan_n))
            PlacementRecoveryScheduler::Instance().SetScanCount(scan_n);
        const double iv = PlacementRecoverIntervalSec();
        loop->RunEvery(iv, []() { PlacementRecoveryScheduler::Instance().Tick(); });
        LOG_INFO << "PlacementRecoveryScheduler (experimental) interval_sec=" << iv;
    }

    // EventLoop 心跳：刷新 /health/live
    loop->RunEvery(kAliveSec, []() { ServiceHealth::Instance().MarkAlive(); });
    loop->RunEvery(kPacketWindowSec, []() { PacketTimingLogWindow(); });
    if (role == "session")
        HealthProbeStore::SetAuthGameDbProbe(&AuthGameDbReachable);
    loop->RunEvery(kHealthProbeSec, [role]() { HealthProbeStore::Instance().Refresh(role); });
    HealthProbeStore::Instance().Refresh(role);
    if (RoleIn(role, {Role::GameDb, Role::All})) {
        loop->RunEvery(kOutboxBacklogSec, []() {
            OpsMetrics::Instance().SetOutboxBacklog(
                static_cast<int64_t>(GameDbOutbox::Instance().CountUnpublished()));
        });
        loop->RunEvery(kOutboxPurgeSec, []() {
            int64_t keep_days = 7;
            if (const char *env = std::getenv("LUNASERVER_OUTBOX_RETENTION_DAYS")) {
                if (*env) {
                    const long v = std::strtol(env, nullptr, 10);
                    if (v >= 0 && v <= 365)
                        keep_days = v;
                }
            }
            if (keep_days <= 0)
                return;
            const int64_t now_sec = std::time(nullptr);
            const int purged =
                GameDbOutbox::Instance().PurgePublishedBefore(now_sec - keep_days * 86400, 500);
            if (purged > 0) {
                LOG_INFO << "GameDbOutbox purged published rows=" << purged
                         << " retention_days=" << keep_days;
            }
        });
        loop->RunEvery(kFriendExpireSec,
                       []() { FriendStore::Instance().ExpireStaleRequests(200); });
    }
}
