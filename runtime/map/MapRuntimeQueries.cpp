/**
 * @file MapRuntimeQueries.cpp
 * @brief MapRuntime：玩家查询、视野快照和地图收件人列表
 */

#include "MapRuntime.h"
#include "MapStaticData.h"
#include "AoiFanoutV2.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

bool MapRuntime::HasPlayer(uint64_t map_instance_id, uint64_t player_id) const {
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto mit = maps_.find(map_instance_id);
        if (mit == maps_.end() || !mit->second)
            return false;
        st = mit->second;
    }
    auto inst = LockInst(st);
    if (st->unloaded)
        return false;
    return st->entities.count(player_id) != 0;
}

void MapRuntime::CollectXz(uint64_t map_instance_id, uint64_t except_player,
                           std::vector<std::pair<float, float>> *out) const {
    if (out)
        out->clear();
    if (!out || map_instance_id == 0)
        return;
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto mit = maps_.find(map_instance_id);
        if (mit == maps_.end() || !mit->second)
            return;
        st = mit->second;
    }
    auto inst = LockInst(st);
    if (st->unloaded)
        return;
    out->reserve(st->entities.size());
    for (const auto &kv : st->entities) {
        if (kv.first == except_player)
            continue;
        out->emplace_back(kv.second.x, kv.second.z);
    }
}

uint32_t MapRuntime::ConnectedCount(uint64_t map_instance_id) const {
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
    uint32_t n = 0;
    for (const auto &kv : st->entities) {
        if (kv.second.connected)
            ++n;
    }
    return n;
}

uint64_t MapRuntime::PlayerMap(uint64_t player_id) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = player_map_.find(player_id);
    return it == player_map_.end() ? 0 : it->second;
}

bool MapRuntime::CollectFullView(uint64_t player_id, FullView *out) const {
    if (out)
        *out = FullView{};
    if (!out || player_id == 0)
        return false;
    out->radius_m = 32.f;
    uint64_t mid = 0;
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto pit = player_map_.find(player_id);
        if (pit == player_map_.end()) {
            out->step = "not_on_map";
            return true;
        }
        mid = pit->second;
        auto mit = maps_.find(mid);
        if (mit == maps_.end() || !mit->second) {
            out->step = "not_on_map";
            return true;
        }
        st = mit->second;
    }
    auto inst = LockInst(st);
    out->map_instance_id = mid;
    if (st->unloaded || !st->data) {
        out->step = "no_map_data";
        return true;
    }
    auto eit = st->entities.find(player_id);
    if (eit == st->entities.end()) {
        out->step = "not_on_map";
        return true;
    }
    out->self = eit->second;
    out->cell_m = st->data->aoi_cell_size();
    out->radius_cells = ResolvedRadius(*st);
    auto cit = st->visible_targets.find(player_id);
    out->cache_n = cit == st->visible_targets.end() ? 0 : cit->second.size();
    // 断线后实体还在，但已经从格子里摘掉，推送兴趣也不再维护。
    // 这时缓存一定是空的；回 ok 加空列表会让客户端把还在画面里的人删掉。
    if (!eit->second.connected) {
        out->step = "viewer_not_online";
        return true;
    }
    const auto ids = VisibleIds(*st, eit->second);
    struct Near {
        uint64_t id = 0;
        float d2 = 0.f;
        MapEntity entity;
    };
    std::vector<Near> picked;
    picked.reserve(ids.size() + 8);
    auto consider = [&](const MapEntity &other) {
        if (other.player_id == player_id || other.player_id == 0 || !other.connected)
            return;
        const float dx = other.PresentedX() - eit->second.PresentedX();
        const float dz = other.PresentedZ() - eit->second.PresentedZ();
        const float d2 = dx * dx + dz * dz;
        const bool in_push = ids.count(other.player_id) != 0;
        const bool within_32 = d2 <= out->radius_m * out->radius_m;
        if (!in_push && !within_32)
            return;
        for (const auto &n : picked) {
            if (n.id == other.player_id)
                return;
        }
        MapEntity shown = other;
        if (shown.aoi_live) {
            shown.x = shown.aoi_x;
            shown.z = shown.aoi_z;
        }
        picked.push_back(Near{other.player_id, d2, shown});
    };
    for (uint64_t tid : ids) {
        auto tit = st->entities.find(tid);
        if (tit != st->entities.end())
            consider(tit->second);
    }
    for (const auto &kv : st->entities)
        consider(kv.second);
    const size_t cap = static_cast<size_t>(st->max_visible > 0 ? st->max_visible : max_visible_);
    aoi::LimitNearest(picked, cap);
    out->interest.reserve(picked.size());
    for (const auto &n : picked)
        out->interest.push_back(n.entity);
    // 格子里还有在线的人，但兴趣集是空的：不能回 ok 加空列表。客户端会按全量替换，
    // 把画面上的人删掉。让它重试，而不是把「周围有人」写成空视野。
    if (out->interest.empty()) {
        // 第一遍漏掉的在线邻居也要补上。周围有人时不能回空表，快照会把人拉回出生点或删掉。
        for (const auto &kv : st->entities) {
            if (kv.first == player_id || !kv.second.connected)
                continue;
            const float dx = kv.second.PresentedX() - eit->second.PresentedX();
            const float dz = kv.second.PresentedZ() - eit->second.PresentedZ();
            if (dx * dx + dz * dz > out->radius_m * out->radius_m)
                continue;
            MapEntity shown = kv.second;
            if (shown.aoi_live) {
                shown.x = shown.aoi_x;
                shown.z = shown.aoi_z;
            }
            out->interest.push_back(shown);
        }
    }
    if (out->interest.empty()) {
        const auto neigh = NeighborhoodIds(*st, eit->second.PresentedX(), eit->second.PresentedZ());
        for (uint64_t id : neigh) {
            if (id == player_id)
                continue;
            auto nit = st->entities.find(id);
            if (nit != st->entities.end() && nit->second.connected) {
                out->ready = false;
                out->step = "view_inconsistent";
                return true;
            }
        }
    }
    out->ready = true;
    out->step = out->interest.empty() ? "view_empty" : "interest_live";
    return true;
}

bool MapRuntime::SnapshotView(uint64_t player_id, MapEntity *self_out,
                              std::vector<MapEntity> *aoi_snapshot,
                              uint64_t *map_instance_id) const {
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
    if (map_instance_id)
        *map_instance_id = mid;
    if (self_out)
        *self_out = eit->second;
    if (!eit->second.connected) {
        if (aoi_snapshot)
            aoi_snapshot->clear();
        return true;
    }
    FillSnapshot(*st, player_id, aoi_snapshot);
    return true;
}

void MapRuntime::CopyVisibleSets(
    std::vector<std::pair<uint64_t, std::vector<uint64_t>>> *out) const {
    if (!out)
        return;
    out->clear();
    std::vector<std::shared_ptr<InstanceState>> maps;
    {
        std::lock_guard<std::mutex> reg(mu_);
        maps.reserve(maps_.size());
        for (const auto &kv : maps_) {
            if (kv.second)
                maps.push_back(kv.second);
        }
    }
    for (const auto &st : maps) {
        auto inst = LockInst(st);
        if (!st || st->unloaded)
            continue;
        for (const auto &kv : st->visible_targets) {
            std::vector<uint64_t> ids(kv.second.begin(), kv.second.end());
            std::sort(ids.begin(), ids.end());
            out->emplace_back(kv.first, std::move(ids));
        }
    }
}

int MapRuntime::TotalEntityCount() const {
    std::lock_guard<std::mutex> lk(mu_);
    int n = 0;
    for (const auto &kv : maps_) {
        if (kv.second)
            n += kv.second->entity_count.load(std::memory_order_relaxed);
    }
    return n;
}

bool MapRuntime::ViewerConnected(uint64_t player_id) const {
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> reg(mu_);
        auto pit = player_map_.find(player_id);
        if (pit == player_map_.end())
            return false;
        auto mit = maps_.find(pit->second);
        if (mit == maps_.end() || !mit->second)
            return false;
        st = mit->second;
    }
    auto inst = LockInst(st);
    auto eit = st->entities.find(player_id);
    return eit != st->entities.end() && eit->second.connected;
}

std::vector<uint64_t> MapRuntime::ListPlayers() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<uint64_t> out;
    out.reserve(player_map_.size());
    for (const auto &kv : player_map_)
        out.push_back(kv.first);
    return out;
}

void MapRuntime::ListMapRecipients(uint64_t map_instance_id,
                                   std::vector<MapRecipient> *out) const {
    if (!out || map_instance_id == 0)
        return;
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = maps_.find(map_instance_id);
        if (it == maps_.end() || !it->second)
            return;
        st = it->second;
    }
    auto inst = LockInst(st);
    out->reserve(out->size() + st->entities.size());
    for (const auto &kv : st->entities) {
        const auto &e = kv.second;
        if (!e.connected)
            continue;
        MapRecipient r;
        r.player_id = e.player_id;
        r.gateway_instance_id = e.gateway_instance_id;
        r.session_id = e.session_id;
        r.x = e.x;
        r.z = e.z;
        out->push_back(std::move(r));
    }
}

void MapRuntime::ListEntityWatchers(uint64_t map_instance_id, uint64_t entity_id,
                                    std::vector<MapRecipient> *out, bool include_self) const {
    if (!out || map_instance_id == 0 || entity_id == 0)
        return;
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = maps_.find(map_instance_id);
        if (it == maps_.end() || !it->second)
            return;
        st = it->second;
    }
    auto inst = LockInst(st);
    auto push_if_connected = [&](uint64_t pid) {
        auto eit = st->entities.find(pid);
        if (eit == st->entities.end() || !eit->second.connected)
            return;
        const auto &e = eit->second;
        MapRecipient r;
        r.player_id = e.player_id;
        r.gateway_instance_id = e.gateway_instance_id;
        r.session_id = e.session_id;
        r.x = e.x;
        r.z = e.z;
        out->push_back(std::move(r));
    };
    if (include_self)
        push_if_connected(entity_id);
    auto wit = st->watchers.find(entity_id);
    if (wit != st->watchers.end()) {
        out->reserve(out->size() + wit->second.size());
        for (uint64_t viewer_id : wit->second) {
            if (viewer_id == entity_id)
                continue;
            push_if_connected(viewer_id);
        }
    }
}

bool MapRuntime::UpdateEntityIdentity(uint64_t player_id, uint32_t hero_id, uint32_t profession_id,
                                      AoiPushBatch *pushes) {
    if (player_id == 0)
        return false;
    uint64_t mid = 0;
    std::shared_ptr<InstanceState> st;
    {
        std::lock_guard<std::mutex> lk(mu_);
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
    auto eit = st->entities.find(player_id);
    if (eit == st->entities.end())
        return false;
    MapEntity &subject = eit->second;
    subject.hero_id = hero_id;
    subject.profession_id = profession_id != 0 ? profession_id : 1u;
    ++subject.state_seq;
    if (pushes) {
        pushes->map_instance_id = mid;
        auto wit = st->watchers.find(player_id);
        if (wit != st->watchers.end()) {
            for (uint64_t viewer_id : wit->second) {
                if (viewer_id == player_id)
                    continue;
                auto vit = st->entities.find(viewer_id);
                if (vit == st->entities.end() || !vit->second.connected)
                    continue;
                AoiRecipientEvent ev;
                ev.recipient_id = viewer_id;
                ev.gateway_instance_id = vit->second.gateway_instance_id;
                ev.session_id = vit->second.session_id;
                ev.op = 1;  // ENTER：仅在低频切职时刷新观察者的角色外观/职业
                ev.snapshot = subject;
                pushes->events.push_back(std::move(ev));
            }
        }
    }
    return true;
}
