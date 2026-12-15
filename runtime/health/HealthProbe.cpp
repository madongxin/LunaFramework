/**
 * @file HealthProbe.cpp
 * @brief HealthProbeStore 实现：周期 Refresh 与快照/Fresh 判定
 */

#include "HealthProbe.h"
#include "TimeNow.h"

#include "FormalMode.h"

#include "MapCatalog.h"

#include <atomic>
#include <chrono>
#include <mutex>

#include "HealthyLogicSnapshot.h"
#include "RedisPool.h"
#include "Connection.h"
#include "ConnectionPool.h"
#include "BrpcGameDbRepository.h"
#include "GatewayRpcChannels.h"
#include "ServiceHealth.h"
#include "IServiceRegistry.h"

namespace {}  // namespace

HealthProbeStore &HealthProbeStore::Instance() {
    static HealthProbeStore g;
    return g;
}

namespace {
std::atomic<bool> g_gw_tcp_listening{false};
std::mutex g_auth_probe_mu;
HealthProbeStore::AuthGameDbProbeFn g_auth_gamedb_probe;
}

void HealthProbeStore::SetGatewayTcpListening(bool v) {
    g_gw_tcp_listening.store(v, std::memory_order_release);
}

bool HealthProbeStore::GatewayTcpListening() {
    return g_gw_tcp_listening.load(std::memory_order_acquire);
}

void HealthProbeStore::SetAuthGameDbProbe(AuthGameDbProbeFn fn) {
    std::lock_guard<std::mutex> lk(g_auth_probe_mu);
    g_auth_gamedb_probe = std::move(fn);
}

std::shared_ptr<const HealthProbeSnapshot> HealthProbeStore::Current() const {
    return std::atomic_load_explicit(&snap_, std::memory_order_acquire);
}

bool HealthProbeStore::Fresh(int max_age_ms) const {
    auto s = Current();
    if (!s || s->updated_unix_ms == 0)
        return false;
    return (WallNowMs() - s->updated_unix_ms) <= max_age_ms;
}

void HealthProbeStore::Refresh(const std::string &role) {
    auto next = std::make_shared<HealthProbeSnapshot>();
    next->updated_unix_ms = WallNowMs();
    next->ok = true;
    next->detail = "ok";
    auto prev = Current();
    const int prev_fail = prev ? prev->consecutive_failures : 0;
    const int prev_ok = prev ? prev->consecutive_successes : 0;

    const bool need_redis =
        (role == "session" || role == "gateway" || role == "gamelogic" || role == "all");
    if (need_redis) {
        IRedisPool &pool = RedisPool::Instance();
        auto lease = pool.Acquire(500);
        if (!lease || !lease->Ping()) {
            next->ok = false;
            next->detail = "redis ping failed";
        } else if (role == "session" || role == "gateway" || role == "all") {
            auto logic = HealthyLogicSnapshotStore::Instance().Current();
            bool logic_ok = logic && logic->version != 0 &&
                            logic->state != HealthyLogicSnapshot::State::kEmpty &&
                            logic->state != HealthyLogicSnapshot::State::kBootstrap;
            if (!logic_ok && role == "gateway") {
                auto cs = GatewayRpcChannels::Instance().CurrentSnapshot();
                logic_ok = cs && !cs->logic.empty();
            }
            if (!logic_ok) {
                next->ok = false;
                if (!logic || logic->version == 0)
                    next->detail = "logic snapshot missing";
                else if (logic->state == HealthyLogicSnapshot::State::kEmpty)
                    next->detail = "NO_HEALTHY_GAMELOGIC";
                else
                    next->detail = "STARTING";
            }
        }
    }

    if (next->ok && (role == "gamedb" || (role == "all" && FormalModeAllowsMysql("all")))) {
        auto *pool = ConnectionPool::getconnectionPool();
        if (!pool || !pool->isInitialized()) {
            next->ok = false;
            next->detail = "mysql pool not initialized";
        } else {
            auto c = pool->getConnection();
            if (!c) {
                next->ok = false;
                next->detail = "mysql acquire failed";
            } else {
                MYSQL_RES *res = c->query("SELECT 1");
                if (!res) {
                    next->ok = false;
                    next->detail = "mysql SELECT 1 failed";
                } else {
                    mysql_free_result(res);
                }
            }
        }
    }

    if (next->ok && role == "gateway") {
        if (!HealthProbeStore::GatewayTcpListening()) {
            next->ok = false;
            next->detail = "tcp not listening";
        } else if (!GatewayRpcChannels::Instance().ready()) {
            next->ok = false;
            next->detail = "session rpc channel not ready";
        }
    }
    if (next->ok && (role == "gamelogic" || role == "globalservice" || role == "all")) {
        if (!BrpcGameDbRepository::Instance().started() ||
            !BrpcGameDbRepository::Instance().Ping(800)) {
            next->ok = false;
            next->detail = "gamedb rpc unreachable";
        }
    }
    if (next->ok && role == "session") {
        AuthGameDbProbeFn probe;
        {
            std::lock_guard<std::mutex> lk(g_auth_probe_mu);
            probe = g_auth_gamedb_probe;
        }
        if (!probe || !probe(800)) {
            next->ok = false;
            next->detail = "auth gamedb unreachable";
        }
    }

    if (next->ok && FormalModeEnabled() &&
        (role == "gateway" || role == "gamelogic" || role == "all")) {
        std::string merr;
        if (!MapCatalog::Instance().EnsureDefault(&merr) || MapCatalog::Instance().empty() ||
            MapCatalog::Instance().map_manifest_version() == 0) {
            next->ok = false;
            next->detail = merr.empty() ? "map catalog missing" : merr;
        }
    }

    if (next->ok) {
        next->consecutive_successes = prev_ok + 1;
        next->consecutive_failures = 0;
        if (prev && prev->updated_unix_ms != 0 && !prev->ok && next->consecutive_successes < 2) {
            next->ok = false;
            next->detail = std::string("recovering:") + prev->detail;
        }
    } else {
        next->consecutive_failures = prev_fail + 1;
        next->consecutive_successes = 0;
    }

    if (next->consecutive_failures >= 2 && (!prev || prev->ok || prev->consecutive_failures < 2)) {
        const std::string svc = ServiceHealth::Instance().service();
        const std::string sid = ServiceHealth::Instance().server_id();
        if (!svc.empty() && !sid.empty()) {
            ServiceRegistryFacade::Get().Active().SetInstanceStatus(svc, sid, "NOT_READY");
            StaticServiceRegistry::Get().SetInstanceStatus(svc, sid, "NOT_READY");
        }
    }
    if (next->ok && prev && !prev->ok) {
        const std::string svc = ServiceHealth::Instance().service();
        const std::string sid = ServiceHealth::Instance().server_id();
        if (!svc.empty() && !sid.empty()) {
            ServiceRegistryFacade::Get().Active().SetInstanceStatus(svc, sid, "UP");
            StaticServiceRegistry::Get().SetInstanceStatus(svc, sid, "UP");
        }
    }

    std::atomic_store_explicit(&snap_, std::shared_ptr<const HealthProbeSnapshot>(next),
                               std::memory_order_release);
}
