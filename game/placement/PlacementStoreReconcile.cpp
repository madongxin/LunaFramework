/**
 * @file PlacementStoreReconcile.cpp
 * @brief 占位对账与恢复扫描（ReconcileGhostOccupancy / 成员查询 / 租约过期扫描）
 */

#include "PlacementStore.h"
#include "PlacementStoreInternal.h"

#include "Logging.h"
#include "RedisPool.h"

#include <map>
#include <vector>

using namespace placement_store_internal;
using namespace placement_store_lua;
size_t
PlacementStore::ReconcileGhostOccupancy(const std::function<bool(uint64_t player_id)> &keep_online,
                                        size_t limit) {
    if (!available_)
        return 0;
    const size_t cap = limit > 0 ? limit : 128;
    size_t n = 0;
    size_t inspected = 0;
    static std::string cursor_hold = "0";
    std::string cursor = cursor_hold;
    const std::string match = key_prefix_ + "map:occ:*";
    int rounds = 0;
    do {
        auto lease = RedisPool::Instance().Acquire();
        if (!lease)
            break;
        std::vector<std::string> reply;
        if (!lease->Eval(kLuaScanOcc, {}, {cursor, match, "256"}, &reply) || reply.empty())
            break;
        cursor = reply[0];
        lease = RedisPool::Lease();
        for (size_t i = 1; i < reply.size() && inspected < cap && n < cap; ++i) {
            const std::string &occ_key = reply[i];
            auto lease2 = RedisPool::Instance().Acquire();
            if (!lease2)
                break;
            // 抽样，禁止 SMEMBERS 整条分线。在线玩家也计入 inspected，避免 600 人时扫完整集。
            std::vector<std::string> members;
            const size_t want = cap - inspected;
            if (!lease2->Eval(
                    kLuaSrandMember,
                    {occ_key}, {std::to_string(want)}, &members)) {
                lease2 = RedisPool::Lease();
                continue;
            }
            lease2 = RedisPool::Lease();
            for (const auto &ms : members) {
                const uint64_t pid = ParseU64(ms);
                if (pid == 0)
                    continue;
                ++inspected;
                if (keep_online && keep_online(pid)) {
                    if (inspected >= cap)
                        break;
                    continue;
                }
                auto lease3 = RedisPool::Instance().Acquire();
                if (!lease3)
                    break;
                std::vector<std::string> r2;
                if (lease3->Eval(kLuaSremPark, {occ_key, PresKey(pid)},
                                 {key_prefix_, ms, std::to_string(NowUnixSec())}, &r2) &&
                    !r2.empty() && r2[0] == "1") {
                    ++n;
                    if (r2.size() > 2 && HasLineStatusHook()) {
                        const uint64_t inst = ParseU64(r2[2]);
                        PlacementRecord rec;
                        if (inst != 0 && Get(inst, &rec) && rec.map_template_id != 0)
                            FireLineStatus(rec.realm_id, rec.map_template_id);
                    }
                }
                lease3 = RedisPool::Lease();
                if (n >= cap || inspected >= cap)
                    break;
            }
        }
        if (inspected >= cap || n >= cap)
            break;
        if (++rounds > 8)
            break;
    } while (cursor != "0" && inspected < cap && n < cap);
    cursor_hold = cursor;
    return n;
}

size_t PlacementStore::ReclaimStaleReservations(
    const std::function<bool(uint64_t player_id)> &keep_reservation, size_t limit) {
    if (!available_)
        return 0;
    const size_t cap = limit > 0 ? limit : 64;
    size_t n = 0;
    size_t inspected = 0;
    // 页内没看完的 pid 留到下一次，避免 SCAN 游标已经跳过它们。
    static std::string cursor_hold = "0";
    static std::vector<std::string> pending;
    const std::string match = key_prefix_ + "map:pres:*";
        if (pending.empty()) {
        auto lease = RedisPool::Instance().Acquire();
        if (!lease)
            return 0;
        std::vector<std::string> reply;
        // COUNT 是字典抽样，不是命中数。库里有几万个键时，小 COUNT 几乎扫不到目标。
        if (!lease->Eval(kLuaScanPres, {}, {cursor_hold, match, "256"}, &reply) || reply.empty())
            return 0;
        cursor_hold = reply[0];
        pending.assign(reply.begin() + 1, reply.end());
    }
    while (!pending.empty() && inspected < cap && n < cap) {
        const uint64_t pid = ParseU64(pending.back());
        pending.pop_back();
        if (pid == 0)
            continue;
        ++inspected;
        if (keep_reservation && keep_reservation(pid))
            continue;
        if (ReleaseByPlayer(pid))
            ++n;
    }
    return n;
}

bool PlacementStore::ListOccupants(uint64_t map_instance_id, std::vector<uint64_t> *out) {
    if (!out)
        return false;
    out->clear();
    if (!available_ || map_instance_id == 0)
        return false;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return false;
    std::vector<std::string> members;
    if (!lease->SMembers(OccKey(map_instance_id), &members))
        return false;
    for (const auto &m : members) {
        const uint64_t pid = ParseU64(m);
        if (pid != 0)
            out->push_back(pid);
    }
    return true;
}

bool PlacementStore::GetPlayerPresence(uint64_t player_id, uint64_t *map_instance_id) {
    if (!map_instance_id)
        return false;
    *map_instance_id = 0;
    if (!available_ || player_id == 0)
        return false;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return false;
    std::map<std::string, std::string> fields;
    if (!lease->HGetAll(PresKey(player_id), &fields))
        return false;
    auto it = fields.find("mapInstanceId");
    if (it != fields.end())
        *map_instance_id = ParseU64(it->second);
    return true;
}

uint32_t PlacementStore::Occupancy(uint64_t map_instance_id) {
    if (!available_ || map_instance_id == 0)
        return 0;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return 0;
    std::vector<std::string> keys{OccKey(map_instance_id)};
    std::vector<std::string> args;
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaScard, keys, args, &reply) || reply.empty())
        return 0;
    return static_cast<uint32_t>(ParseU64(reply[0]));
}

int64_t PlacementStore::SumAllOccupancy(size_t max_keys) {
    if (!available_)
        return 0;
    const size_t lim = max_keys > 0 ? max_keys : 64;
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return 0;
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaSumOccupancy, {}, {key_prefix_ + "map:occ:*", std::to_string(lim)}, &reply) ||
        reply.empty())
        return 0;
    return ParseI64(reply[0]);
}

bool PlacementStore::ExpireLeaseToRecovering(uint64_t map_instance_id, PlacementRecord *out,
                                             std::string *err) {
    if (!available_ || map_instance_id == 0) {
        if (err)
            *err = "invalid";
        return false;
    }
    auto lease = RedisPool::Instance().Acquire();
    if (!lease) {
        if (err)
            *err = "pool exhausted";
        return false;
    }
    std::vector<std::string> keys{InstKey(map_instance_id)};
    std::vector<std::string> args{std::to_string(NowUnixSec())};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaExpireToRecovering, keys, args, &reply) || reply.size() < 2) {
        if (err)
            *err = "lua failed";
        return false;
    }
    if (reply[0] != "1" || (reply.size() > 1 && reply[1] != "OK")) {
        if (err)
            *err = reply.size() > 2 ? reply[2] : (reply.size() > 1 ? reply[1] : "rejected");
        return false;
    }
    if (out)
        Get(map_instance_id, out);
    LOG_INFO << "PlacementStore lease expired -> RECOVERING map=" << map_instance_id;
    return true;
}

bool PlacementStore::ScanRecoveryCandidates(std::string *cursor, size_t count,
                                            std::vector<uint64_t> *expired_ready,
                                            std::vector<uint64_t> *recovering) {
    if (!available_ || !cursor || !expired_ready || !recovering)
        return false;
    expired_ready->clear();
    recovering->clear();
    auto lease = RedisPool::Instance().Acquire();
    if (!lease)
        return false;
    const std::string match = key_prefix_ + "map:inst:*";
    std::vector<std::string> keys;
    std::vector<std::string> args{*cursor, match, std::to_string(count > 0 ? count : 32),
                                  std::to_string(NowUnixSec())};
    std::vector<std::string> reply;
    if (!lease->Eval(kLuaScanRecovery, keys, args, &reply) || reply.empty())
        return false;
    *cursor = reply[0];
    for (size_t i = 1; i < reply.size(); ++i) {
        const std::string &t = reply[i];
        if (t.size() < 3)
            continue;
        const uint64_t id = ParseU64(t.substr(2));
        if (id == 0)
            continue;
        if (t[0] == 'E')
            expired_ready->push_back(id);
        else if (t[0] == 'R')
            recovering->push_back(id);
    }
    return true;
}
