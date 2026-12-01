/**
 * @file PlacementRecoveryScheduler.cpp
 * @brief PlacementRecoveryScheduler 实现：实验性占位恢复 Tick
 */

#include "PlacementRecoveryScheduler.h"

#include "Logging.h"
#include "OpsMetrics.h"
#include "PlacementStore.h"
#include "RedisPool.h"

#include <cstdlib>
#include <string>
#include <vector>
#include "ProcessEnvConfig.h"

namespace {

// KEYS[1]=lease_key ARGV[1]=instance_id ARGV[2]=ttl_sec
// 持有者续租，或 NX 抢占；返回 1=leader 0=follower
constexpr const char *kLeaderScript = R"LUA(
local cur = redis.call('GET', KEYS[1])
if cur == ARGV[1] then
  redis.call('EXPIRE', KEYS[1], tonumber(ARGV[2]))
  return 1
end
if cur == false then
  local ok = redis.call('SET', KEYS[1], ARGV[1], 'EX', tonumber(ARGV[2]), 'NX')
  if ok then return 1 end
  return 0
end
return 0
)LUA";

}  // namespace

PlacementRecoveryScheduler &PlacementRecoveryScheduler::Instance() {
    static PlacementRecoveryScheduler g;
    return g;
}

void PlacementRecoveryScheduler::SetScanCount(size_t n) {
    if (n > 0)
        scan_count_ = n;
}

void PlacementRecoveryScheduler::SetInstanceId(const std::string &id) { instance_id_ = id; }

void PlacementRecoveryScheduler::SetKeyPrefix(const std::string &prefix) {
    if (!prefix.empty())
        key_prefix_ = prefix;
    cursor_ = "0";
}

void PlacementRecoveryScheduler::SetLeaderLeaseSec(int sec) {
    if (sec > 0)
        leader_lease_sec_ = sec;
}

bool PlacementRecoveryScheduler::TryAcquireOrRenewLeader() {
    if (instance_id_.empty()) {
        if (const char *env = InstanceIdEnvRaw())
            instance_id_ = env;
    }
    if (instance_id_.empty()) {
        // 单测/单实例兼容：无 id 时允许跑（视为单领导者）
        is_leader_ = true;
        return true;
    }
    IRedisPool &redis_pool_2 = RedisPool::Instance();
    if (!redis_pool_2.ready()) {
        is_leader_ = false;
        return false;
    }
    IRedisPool &redis_pool_1 = RedisPool::Instance();
    auto lease = redis_pool_1.Acquire();
    if (!lease) {
        is_leader_ = false;
        return false;
    }
    const std::string key = key_prefix_ + "placement:recovery:leader";
    std::vector<std::string> out;
    if (!lease->Eval(kLeaderScript, {key}, {instance_id_, std::to_string(leader_lease_sec_)},
                     &out)) {
        is_leader_ = false;
        return false;
    }
    is_leader_ = !out.empty() && (out[0] == "1" || out[0] == "1.0");
    return is_leader_;
}

void PlacementRecoveryScheduler::Tick() {
    IPlacementStore &placement_10 = PlacementStore::Instance();
    if (!placement_10.Available())
        return;

    if (!TryAcquireOrRenewLeader()) {
        ++leader_skip_;
        return;
    }

    // 大 keyspace 下单次 SCAN 常扫不到目标；一轮 Tick 内推进多轮 cursor（有界）。
    constexpr int kMaxScanRounds = 128;
    for (int round = 0; round < kMaxScanRounds; ++round) {
        std::vector<uint64_t> expired;
        std::vector<uint64_t> recovering;
        IPlacementStore &placement_9 = PlacementStore::Instance();
        if (!placement_9.ScanRecoveryCandidates(&cursor_, scan_count_, &expired,
                                                               &recovering)) {
            cursor_ = "0";
            return;
        }

        for (uint64_t mid : expired) {
            PlacementRecord before;
            IPlacementStore &placement_8 = PlacementStore::Instance();
            placement_8.Get(mid, &before);
            PlacementRecord after;
            std::string err;
            IPlacementStore &placement_7 = PlacementStore::Instance();
            if (!placement_7.ExpireLeaseToRecovering(mid, &after, &err)) {
                ++recover_fail_;
                IOpsMetrics &ops_4 = OpsMetrics::Instance();
                ops_4.IncPlacementRecoverFail();
                LOG_WARN << "PlacementRecovery: expire failed map=" << mid << " err=" << err;
                continue;
            }
            IPlacementStore &placement_6 = PlacementStore::Instance();
            placement_6.AppendAudit(
                mid, "EXPIRE_RECOVERING", before.owner_logic_server_id, after.owner_logic_server_id,
                before.owner_epoch, after.owner_epoch, "lease_expired");
            recovering.push_back(mid);
        }

        for (uint64_t mid : recovering) {
            PlacementRecord cur;
            IPlacementStore &placement_5 = PlacementStore::Instance();
            if (!placement_5.Get(mid, &cur))
                continue;
            if (cur.state != PlacementState::Recovering)
                continue;
                IPlacementStore &placement_4 = PlacementStore::Instance();
            const std::string new_owner =
                placement_4.PickHealthyOwner(cur.owner_logic_server_id);
            if (new_owner.empty() || new_owner == cur.owner_logic_server_id) {
                ++recover_fail_;
                IOpsMetrics &ops_3 = OpsMetrics::Instance();
                ops_3.IncPlacementRecoverFail();
                LOG_WARN << "PlacementRecovery: no alternate owner map=" << mid
                         << " stuck_owner=" << cur.owner_logic_server_id;
                continue;
            }
            PlacementRecord out;
            std::string err;
            const std::string idem = "auto-recover:" + std::to_string(mid) + ":" +
                                     std::to_string(cur.owner_epoch) + ":" + new_owner;
            IPlacementStore &placement_3 = PlacementStore::Instance();
            if (!placement_3.Migrate(mid, new_owner, cur.owner_epoch, idem, &out,
                                                    &err)) {
                ++recover_fail_;
                IOpsMetrics &ops_2 = OpsMetrics::Instance();
                ops_2.IncPlacementRecoverFail();
                LOG_WARN << "PlacementRecovery: migrate failed map=" << mid << " -> " << new_owner
                         << " err=" << err;
                IPlacementStore &placement_2 = PlacementStore::Instance();
                placement_2.AppendAudit(mid, "MIGRATE_FAIL",
                                                       cur.owner_logic_server_id, new_owner,
                                                       cur.owner_epoch, cur.owner_epoch, err);
                continue;
            }
            ++recover_ok_;
            IOpsMetrics &ops_1 = OpsMetrics::Instance();
            ops_1.IncPlacementRecoverOk();
            IPlacementStore &placement_1 = PlacementStore::Instance();
            placement_1.AppendAudit(mid, "MIGRATE_OK", cur.owner_logic_server_id,
                                                   out.owner_logic_server_id, cur.owner_epoch,
                                                   out.owner_epoch, "auto_scheduler");
            LOG_WARN << "PlacementRecovery: map=" << mid << " " << cur.owner_logic_server_id << "@"
                     << cur.owner_epoch << " -> " << out.owner_logic_server_id << "@"
                     << out.owner_epoch << " (客户端需重新进图/安全点，非无损实时恢复)";
        }

        if (cursor_ == "0")
            break;
    }
}
