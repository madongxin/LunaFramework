/**
 * @file MapRuntimeEnterLeave.cpp
 * @brief MapRuntime Enter/Leave/Disconnect/Reconnect/Unload 等（原样搬迁）
 */

#include "MapRuntime.h"
#include "MapRuntimeInternal.h"

#include "AoiEvidence.h"
#include "AoiFanoutV2.h"
#include "AoiLeaveReason.h"
#include "AoiMembership.h"
#include "Logging.h"
#include "MoveSendConfig.h"
#include "OpsMetrics.h"
#include "ServerStats.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace map_runtime_internal;

void MapRuntime::ResetClientSeq(uint64_t player_id) {
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto mit = player_map_.find(player_id);
        if (mit == player_map_.end())
            return;
        auto iit = maps_.find(mit->second);
        if (iit == maps_.end() || !iit->second)
            return;
        st = iit->second;
    }
    auto inst = LockInst(st);
    auto eit = st->entities.find(player_id);
    if (eit != st->entities.end())
        eit->second.last_client_seq = 0;
}

bool MapRuntime::Enter(uint64_t map_instance_id, std::shared_ptr<const MapStaticData> data,
                       MapEntity entity, MapEntity *self_out, std::vector<MapEntity> *aoi_snapshot,
                       AoiPushBatch *pushes, std::string *err, int view_radius_cells,
                       int max_visible) {
    if (map_instance_id == 0 || entity.player_id == 0 || !data) {
        if (err)
            *err = "invalid enter";
        return false;
    }
    if (!Finite4(entity.x, entity.y, entity.z, entity.yaw)) {
        if (err)
            *err = "ERR_INVALID_POSITION";
        return false;
    }
    std::shared_ptr<InstanceState> st;
    std::shared_ptr<InstanceState> old;
    uint64_t old_id = 0;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto &slot = maps_[map_instance_id];
        if (!slot) {
            slot = std::make_shared<InstanceState>();
            slot->data = data;
            int radius = view_radius_cells >= 0 ? view_radius_cells : view_radius_;
            const int over = AoiV2RadiusOverride();
            if (over >= 0)
                radius = over;
            slot->view_radius = radius;
            int cap = max_visible >= 0 ? max_visible : max_visible_;
            if (cap < 1)
                cap = 1;
            if (cap > 200)
                cap = 200;
            slot->max_visible = cap;
            slot->epoch = next_epoch_++;
        } else if (!slot->data) {
            slot->data = data;
            if (slot->view_radius < 0)
                slot->view_radius = view_radius_cells >= 0 ? view_radius_cells : view_radius_;
        }
        st = slot;
        auto pit = player_map_.find(entity.player_id);
        if (pit != player_map_.end() && pit->second != map_instance_id) {
            old_id = pit->second;
            auto oit = maps_.find(old_id);
            if (oit != maps_.end())
                old = oit->second;
        }
    }
    InstLock lock_a;
    InstLock lock_b;
    if (old && old_id != map_instance_id) {
        if (old_id < map_instance_id) {
            lock_a = LockInst(old);
            lock_b = LockInst(st);
        } else {
            lock_a = LockInst(st);
            lock_b = LockInst(old);
        }
    } else {
        lock_a = LockInst(st);
    }
    if (!st || st->unloaded) {
        if (err)
            *err = "map unloaded";
        return false;
    }
    bool old_empty = false;
    if (old && old_id != map_instance_id && !old->unloaded) {
        RemovePlayerInterest(old.get(), old_id, entity.player_id, pushes, true);
        old_empty = old->entity_count.load(std::memory_order_relaxed) == 0;
    }
    auto existing = st->entities.find(entity.player_id);
    if (existing != st->entities.end()) {
        entity.state_seq = existing->second.state_seq;
        entity.last_client_seq = 0;
        entity.last_move_server_ms = existing->second.last_move_server_ms;
        entity.last_client_time_ms = existing->second.last_client_time_ms;
        if (entity.x == 0 && entity.y == 0 && entity.z == 0) {
            entity.x = existing->second.x;
            entity.y = existing->second.y;
            entity.z = existing->second.z;
            entity.yaw = existing->second.yaw;
        }
        RemovePlayerInterest(st.get(), map_instance_id, entity.player_id, pushes, true);
    }
    entity.connected = true;
    entity.disconnected_ms = 0;
    if (entity.state_seq == 0)
        entity.state_seq = 1;
    st->entities[entity.player_id] = entity;
    st->entity_count.fetch_add(1, std::memory_order_relaxed);
    PlaceInCell(st.get(), entity);
    if (AoiV2VisibleSet()) {
        auto &self = st->entities[entity.player_id];
        SyncVisibleSubject(st.get(), self, NowMs(), map_instance_id, pushes);
        const std::vector<uint64_t> around = NeighborhoodIds(*st, entity.x, entity.z);
        for (uint64_t id : around) {
            if (id == entity.player_id)
                continue;
            auto it = st->entities.find(id);
            if (it == st->entities.end())
                continue;
            SyncVisibleSubject(st.get(), it->second, NowMs(), map_instance_id, pushes);
        }
    } else {
        std::vector<uint64_t> viewers = NeighborhoodIds(*st, entity.x, entity.z);
        viewers.push_back(entity.player_id);
        RefreshViewers(st.get(), viewers, 0, entity.player_id, map_instance_id, pushes);
    }
    FillSnapshot(*st, entity.player_id, aoi_snapshot);
    if (self_out)
        *self_out = entity;
    if (lock_a.owns_lock())
        lock_a.unlock();
    if (lock_b.owns_lock())
        lock_b.unlock();
    if (old_id != 0) {
        std::lock_guard<std::mutex> reg(mu_);
        auto pit = player_map_.find(entity.player_id);
        if (pit != player_map_.end() && pit->second == old_id)
            player_map_.erase(pit);
    }
    if (old_empty)
        RetireIfEmpty(old_id, old);
    if (!PublishPlayer(entity.player_id, map_instance_id, st)) {
        {
            auto rollback = LockInst(st);
            if (st->entities.count(entity.player_id) != 0)
                RemovePlayerInterest(st.get(), map_instance_id, entity.player_id, pushes, true);
        }
        std::lock_guard<std::mutex> reg(mu_);
        auto pit = player_map_.find(entity.player_id);
        if (pit != player_map_.end() && pit->second == map_instance_id)
            player_map_.erase(pit);
        if (err)
            *err = "map unloaded";
        return false;
    }
    return true;
}

bool MapRuntime::Leave(uint64_t map_instance_id, uint64_t player_id, AoiPushBatch *pushes) {
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto mit = maps_.find(map_instance_id);
        if (mit == maps_.end() || !mit->second)
            return false;
        st = mit->second;
    }
    bool empty = false;
    {
        auto inst = LockInst(st);
        if (st->unloaded || st->entities.count(player_id) == 0)
            return false;
        RemovePlayerInterest(st.get(), map_instance_id, player_id, pushes, true);
        empty = st->entity_count.load(std::memory_order_relaxed) == 0;
    }
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto pit = player_map_.find(player_id);
        if (pit != player_map_.end() && pit->second == map_instance_id)
            player_map_.erase(pit);
    }
    if (empty)
        RetireIfEmpty(map_instance_id, st);
    return true;
}

size_t MapRuntime::DropExcept(uint64_t map_instance_id, const std::unordered_set<uint64_t> &keep,
                              AoiPushBatch *pushes) {
    std::vector<uint64_t> drop;
    {
        std::shared_ptr<InstanceState> st;
        {
            std::lock_guard<std::mutex> reg(mu_);
            auto mit = maps_.find(map_instance_id);
            if (mit == maps_.end() || !mit->second)
                return 0;
            st = mit->second;
        }
        auto inst = LockInst(st);
        if (st->unloaded)
            return 0;
        drop.reserve(st->entities.size());
        for (const auto &kv : st->entities) {
            if (keep.count(kv.first) == 0)
                drop.push_back(kv.first);
        }
    }
    size_t n = 0;
    for (uint64_t pid : drop) {
        if (Leave(map_instance_id, pid, pushes))
            ++n;
    }
    return n;
}

void MapRuntime::LeaveAll(uint64_t player_id, AoiPushBatch *pushes) {
    uint64_t mid = 0;
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto pit = player_map_.find(player_id);
        if (pit == player_map_.end())
            return;
        mid = pit->second;
        auto mit = maps_.find(mid);
        if (mit == maps_.end() || !mit->second) {
            player_map_.erase(pit);
            return;
        }
        st = mit->second;
    }
    bool empty = false;
    {
        auto inst = LockInst(st);
        if (st->unloaded || st->entities.count(player_id) == 0)
            return;
        RemovePlayerInterest(st.get(), mid, player_id, pushes, true);
        empty = st->entity_count.load(std::memory_order_relaxed) == 0;
    }
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto pit = player_map_.find(player_id);
        if (pit != player_map_.end() && pit->second == mid)
            player_map_.erase(pit);
    }
    if (empty)
        RetireIfEmpty(mid, st);
}

size_t MapRuntime::ExpireDisconnected(int64_t grace_ms, AoiPushBatch *pushes) {
    if (grace_ms < 1000)
        grace_ms = 1000;
    const int64_t now = NowMs();
    std::vector<std::shared_ptr<InstanceState>> maps;
    {
        std::lock_guard<std::mutex> reg(mu_);
        maps.reserve(maps_.size());
        for (const auto &mk : maps_) {
            if (mk.second)
                maps.push_back(mk.second);
        }
    }
    std::vector<uint64_t> due;
    for (const auto &st : maps) {
        auto inst = LockInst(st);
        for (const auto &ek : st->entities) {
            const MapEntity &e = ek.second;
            if (e.connected || e.disconnected_ms <= 0 || now - e.disconnected_ms < grace_ms)
                continue;
            due.push_back(e.player_id);
        }
    }
    size_t n = 0;
    for (uint64_t pid : due) {
        uint64_t mid = 0;
        std::shared_ptr<InstanceState> st;
        {
            std::lock_guard<std::mutex> reg(mu_);
            auto pit = player_map_.find(pid);
            if (pit == player_map_.end())
                continue;
            mid = pit->second;
            auto mit = maps_.find(mid);
            if (mit == maps_.end() || !mit->second)
                continue;
            st = mit->second;
        }
        bool erase = false;
        {
            auto inst = LockInst(st);
            if (st->unloaded)
                continue;
            auto eit = st->entities.find(pid);
            if (eit == st->entities.end() || eit->second.connected ||
                eit->second.disconnected_ms <= 0 || now - eit->second.disconnected_ms < grace_ms)
                continue;
            const MapEntity gone = eit->second;
            const std::vector<uint64_t> viewers = NeighborhoodIds(*st, gone.x, gone.z);
            for (uint64_t vid : viewers) {
                if (vid == pid)
                    continue;
                auto rit = st->entities.find(vid);
                if (rit != st->entities.end() && rit->second.connected) {
                    EmitTo(st.get(), pushes, mid, rit->second, 3, gone);
                    CountAoiLeave(AoiLeaveReason::Disconnect, false);
                }
            }
            RemovePlayerInterest(st.get(), mid, pid, pushes, true);
            erase = st->entity_count.load(std::memory_order_relaxed) == 0;
        }
        {
            std::lock_guard<std::mutex> reg(mu_);
            auto pit = player_map_.find(pid);
            if (pit != player_map_.end() && pit->second == mid)
                player_map_.erase(pit);
        }
        if (erase)
            RetireIfEmpty(mid, st);
        ++n;
    }
    return n;
}

bool MapRuntime::Disconnect(uint64_t player_id, AoiPushBatch *pushes) {
    // 必须对邻居发 LEAVE：否则客户端 AOI 模型永不消失（静默断线已在实机压测验证为幽灵模型根因）。
    // entity 保留（erase_entity=false）以便宽限内 Reconnect；LEAVE 走 reliable 推送。
    uint64_t mid = 0;
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto pit = player_map_.find(player_id);
        if (pit == player_map_.end())
            return false;
        mid = pit->second;
        auto mit = maps_.find(mid);
        if (mit == maps_.end() || !mit->second)
            return false;
        st = mit->second;
    }
    auto inst = LockInst(st);
    if (st->unloaded)
        return false;
    auto eit = st->entities.find(player_id);
    if (eit == st->entities.end())
        return false;
    if (!eit->second.connected)
        return true;
    RemovePlayerInterest(st.get(), mid, player_id, pushes, false);
    return true;
}

bool MapRuntime::Reconnect(uint64_t player_id, const std::string &gateway_instance_id,
                           const std::string &session_id, MapEntity *self_out,
                           std::vector<MapEntity> *aoi_snapshot, AoiPushBatch *pushes) {
    uint64_t mid = 0;
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto pit = player_map_.find(player_id);
        if (pit == player_map_.end())
            return false;
        mid = pit->second;
        auto mit = maps_.find(mid);
        if (mit == maps_.end() || !mit->second)
            return false;
        st = mit->second;
    }
    auto inst = LockInst(st);
    if (st->unloaded)
        return false;
    auto eit = st->entities.find(player_id);
    if (eit == st->entities.end())
        return false;
    MapEntity &e = eit->second;
    e.connected = true;
    e.disconnected_ms = 0;
    if (!gateway_instance_id.empty())
        e.gateway_instance_id = gateway_instance_id;
    if (!session_id.empty())
        e.session_id = session_id;
    PlaceInCell(st.get(), e);
    // 重连者本人：静默建可见集 + 快照 ENTER。
    // 邻居：RefreshViewers 发 ENTER（断线已 LEAVE，必须补回；可丢弃推送靠 TrySend 背压）。
    std::vector<uint64_t> viewers = NeighborhoodIds(*st, e.x, e.z);
    viewers.push_back(player_id);
    RefreshViewers(st.get(), viewers, 0, player_id, mid, pushes);
    FillSnapshot(*st, player_id, aoi_snapshot);
    if (pushes && aoi_snapshot) {
        for (const auto &other : *aoi_snapshot) {
            EmitTo(st.get(), pushes, mid, e, 1, other);
            StampEnter(st.get(), pushes, other);
        }
    }
    if (self_out)
        *self_out = e;
    return true;
}

bool MapRuntime::Unload(uint64_t map_instance_id) {
    if (map_instance_id == 0)
        return false;
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto it = maps_.find(map_instance_id);
        if (it == maps_.end() || !it->second)
            return false;
        st = it->second;
        maps_.erase(it);
    }
    std::vector<uint64_t> ids;
    {
        auto inst = LockInst(st);
        st->unloaded = true;
        ids.reserve(st->entities.size());
        for (const auto &kv : st->entities)
            ids.push_back(kv.first);
        st->entities.clear();
        st->cells.clear();
        st->visible_targets.clear();
        st->watchers.clear();
        {
            std::vector<std::pair<uint64_t, uint64_t>> queued;
            for (const auto &sk : st->leave_again)
                for (const auto &vk : sk.second)
                    queued.emplace_back(vk.first, sk.first);
            for (const auto &row : queued)
                DropPendingLeave(st.get(), row.first, row.second,
                                 AoiLeaveDropReason::ViewerOffline);
        }
        st->leave_again.clear();
        st->leave_backoff.clear();
        st->enter_again.clear();
        st->notified.clear();
        st->last_left_ms.clear();
        st->entity_count.store(0, std::memory_order_relaxed);
    }
    std::lock_guard<std::mutex> reg(mu_);
    for (uint64_t id : ids) {
        auto pit = player_map_.find(id);
        if (pit != player_map_.end() && pit->second == map_instance_id)
            player_map_.erase(pit);
    }
    return true;
}
