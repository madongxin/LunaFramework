/**
 * @file GatewayConnRegistry.cpp
 * @brief 本机 conn↔session 绑定表与顶号关闭实现
 */

#include "GatewayConnRegistry.h"

#include "Logging.h"
#include "ServerStats.h"

#include <vector>

GatewayConnRegistry &GatewayConnRegistry::Instance() {
    static GatewayConnRegistry g;
    return g;
}

/** 覆盖绑定并维护 session/player 索引；同 player 旧连接触发 close。 */
void GatewayConnRegistry::Remember(uint64_t connection_id, Bind bind) {
    std::function<void()> close_previous;
    uint64_t new_player_id = 0;
    {
        std::unique_lock<std::shared_mutex> lk(mu_);
        auto it = by_conn_.find(connection_id);
        if (it != by_conn_.end()) {
            // 仅当索引仍指向本连接时才清理（避免误删已被新连接接管的索引）
            if (!it->second.session_id.empty()) {
                auto sit = session_to_conn_.find(it->second.session_id);
                if (sit != session_to_conn_.end() && sit->second == connection_id)
                    session_to_conn_.erase(sit);
            }
            if (it->second.player_id != 0) {
                auto pit = player_to_conn_.find(it->second.player_id);
                if (pit != player_to_conn_.end() && pit->second == connection_id)
                    player_to_conn_.erase(pit);
            }
        }
        if (bind.player_id != 0) {
            auto pit = player_to_conn_.find(bind.player_id);
            if (pit != player_to_conn_.end() && pit->second != connection_id) {
                auto old = by_conn_.find(pit->second);
                if (old != by_conn_.end() && old->second.close_conn)
                    close_previous = old->second.close_conn;
            }
        }
        bind.connection_id = connection_id;
        new_player_id = bind.player_id;
        if (!bind.session_id.empty())
            session_to_conn_[bind.session_id] = connection_id;
        if (bind.player_id != 0)
            player_to_conn_[bind.player_id] = connection_id;
        by_conn_[connection_id] = std::move(bind);
    }
    if (close_previous) {
        // 放锁后再关旧连接，避免同步 close 回调重入 mu_。
        // 新绑定已接管 player_to_conn_。旧 TCP 关闭时 HasNewerBinding 为真，不会 MarkDisconnected。
        LOG_INFO << "GatewayConnRegistry close previous conn player_id=" << new_player_id
                 << " new_conn=" << connection_id;
        close_previous();
    }
}

/** 连接关闭或登出时摘除本地绑定；仅在二级索引仍指向本 connection_id 时才删除，防止误删新连接索引。 */
void GatewayConnRegistry::Forget(uint64_t connection_id) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    auto it = by_conn_.find(connection_id);
    if (it == by_conn_.end())
        return;
    if (!it->second.session_id.empty()) {
        auto sit = session_to_conn_.find(it->second.session_id);
        if (sit != session_to_conn_.end() && sit->second == connection_id)
            session_to_conn_.erase(sit);
    }
    if (it->second.player_id != 0) {
        auto pit = player_to_conn_.find(it->second.player_id);
        if (pit != player_to_conn_.end() && pit->second == connection_id)
            player_to_conn_.erase(pit);
    }
    by_conn_.erase(it);
}

/**
 * 权威路由切换（切图/跨 Logic 迁移后调用）。
 * - 若新旧 `route_version` 均非 0 且新版本更旧，拒绝回写并累计 `route_apply_rejected`，防止乱序 RPC 覆盖新路由。
 */
bool GatewayConnRegistry::ApplyRoute(uint64_t connection_id,
                                     const std::string &gamelogic_instance_id,
                                     uint64_t map_instance_id, uint64_t map_owner_epoch,
                                     uint64_t route_version) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    auto it = by_conn_.find(connection_id);
    if (it == by_conn_.end())
        return false;
    if (route_version != 0 && it->second.route_version != 0 &&
        route_version < it->second.route_version) {
        LOG_WARN << "ApplyRoute rejected player_id=" << it->second.player_id
                 << " old_route_version=" << it->second.route_version
                 << " rejected_route_version=" << route_version;
        ServerStats::route_apply_rejected.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    it->second.gamelogic_instance_id = gamelogic_instance_id;
    it->second.map_instance_id = map_instance_id;
    it->second.map_owner_epoch = map_owner_epoch;
    if (route_version != 0)
        it->second.route_version = route_version;
    return true;
}

/**
 * 原地切换同一条 TCP 连接对应的 session_id / generation / fence_token。
 * 常用于客户端在未断开旧 TCP 时重新登录同一账号：先改绑到新代次，避免随后抵达的旧代次踢人通知误杀本连接。
 */
bool GatewayConnRegistry::RetargetSession(uint64_t connection_id, uint64_t player_id,
                                          const std::string &session_id, uint64_t generation,
                                          const std::string &token) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    auto it = by_conn_.find(connection_id);
    if (it == by_conn_.end() || it->second.player_id != player_id || player_id == 0)
        return false;
    if (!it->second.session_id.empty() && it->second.session_id != session_id) {
        auto sit = session_to_conn_.find(it->second.session_id);
        if (sit != session_to_conn_.end() && sit->second == connection_id)
            session_to_conn_.erase(sit);
    }
    it->second.session_id = session_id;
    it->second.generation = generation;
    if (!token.empty())
        it->second.token = token;
    if (!session_id.empty())
        session_to_conn_[session_id] = connection_id;
    player_to_conn_[player_id] = connection_id;
    return true;
}

/** 按 session_id 拷贝绑定快照（共享锁，不持有锁执行外部回调）。 */
bool GatewayConnRegistry::FindBySession(const std::string &session_id, Bind *out) {
    std::shared_lock<std::shared_mutex> lk(mu_);
    auto sit = session_to_conn_.find(session_id);
    if (sit == session_to_conn_.end())
        return false;
    auto it = by_conn_.find(sit->second);
    if (it == by_conn_.end())
        return false;
    if (out)
        *out = it->second;
    return true;
}

/** 返回本 Gateway 当前已绑定的独立玩家数。 */
int64_t GatewayConnRegistry::BoundPlayerCount() {
    std::shared_lock<std::shared_mutex> lk(mu_);
    return static_cast<int64_t>(player_to_conn_.size());
}

/** 当发现目标 GameLogic 已宕机时，清零仍指向该实例的地图路由，迫使后续重新选线/进图。 */
bool GatewayConnRegistry::ClearDeadLogicRoute(uint64_t connection_id,
                                              const std::string &dead_gamelogic_id) {
    if (connection_id == 0 || dead_gamelogic_id.empty())
        return false;
    std::unique_lock<std::shared_mutex> lk(mu_);
    auto it = by_conn_.find(connection_id);
    if (it == by_conn_.end() || it->second.gamelogic_instance_id != dead_gamelogic_id)
        return false;
    it->second.map_instance_id = 0;
    it->second.map_owner_epoch = 0;
    return true;
}

/**
 * 检查 `player_id` 当前是否已被另一条连接接管。
 * 旧连接关闭回调中必须先调用本函数：若返回 true，说明已发生同机顶号或重连，绝不可对新会话执行 MarkDisconnected。
 */
bool GatewayConnRegistry::HasNewerBinding(uint64_t connection_id, uint64_t player_id) {
    std::shared_lock<std::shared_mutex> lk(mu_);
    if (player_id == 0)
        return false;
    auto pit = player_to_conn_.find(player_id);
    return pit != player_to_conn_.end() && pit->second != connection_id;
}

/** 按 connection_id 拷贝绑定快照。 */
bool GatewayConnRegistry::FindByConnection(uint64_t connection_id, Bind *out) {
    std::shared_lock<std::shared_mutex> lk(mu_);
    auto it = by_conn_.find(connection_id);
    if (it == by_conn_.end())
        return false;
    if (out)
        *out = it->second;
    return true;
}

/** 按 player_id 拷贝当前权威绑定快照。 */
bool GatewayConnRegistry::FindByPlayer(uint64_t player_id, Bind *out) {
    std::shared_lock<std::shared_mutex> lk(mu_);
    auto pit = player_to_conn_.find(player_id);
    if (pit == player_to_conn_.end())
        return false;
    auto it = by_conn_.find(pit->second);
    if (it == by_conn_.end())
        return false;
    if (out)
        *out = it->second;
    return true;
}

/** 按 session_id 投递一帧数据；`urgent=true` 时优先走高水位 `send_frame_urgent` 通道。 */
int GatewayConnRegistry::SendBySession(const std::string &session_id, const std::string &frame,
                                       bool urgent) {
    Bind b;
    if (!FindBySession(session_id, &b) || !b.send_frame)
        return -1;
    if (urgent && b.send_frame_urgent)
        return b.send_frame_urgent(frame);
    return b.send_frame(frame);
}

/**
 * 精确匹配 `player_id` (+ 可选 `session_id` / `generation`) 并立即关闭对应旧连接。
 * 持共享锁收集关闭回调后放锁执行，避免 `close_conn` 同步重入 `Forget()` 引发死锁。
 */
bool GatewayConnRegistry::CloseIfMatch(uint64_t player_id, const std::string &session_id,
                                       uint64_t generation) {
    if (player_id == 0)
        return false;
    std::vector<std::function<void()>> closers;
    {
        std::shared_lock<std::shared_mutex> lk(mu_);
        for (auto &kv : by_conn_) {
            const Bind &b = kv.second;
            if (b.player_id != player_id)
                continue;
            if (!session_id.empty() && b.session_id != session_id)
                continue;
            if (generation != 0 && b.generation != generation)
                continue;
            if (b.close_conn)
                closers.push_back(b.close_conn);
        }
    }
    for (auto &fn : closers) {
        if (fn)
            fn();
    }
    return !closers.empty();
}

/**
 * 顶号优雅踢下线：向匹配旧连接先发送踢出通知帧 `frame`，再经 `grace_sec` 宽限延迟后关闭 TCP。
 * - 锁外将 `work` 通过 `queue_on_loop` 投递到该连接所属 EventLoop 执行，保证 send 与 timer 线程安全；
 * - 延迟到期执行 `guarded_close` 前再次复核 `by_conn_` 中仍是原 `player_id + session_id`，防止连接复用或已改绑后误关。
 */
bool GatewayConnRegistry::NotifyAndCloseIfMatch(uint64_t player_id, const std::string &session_id,
                                                uint64_t generation, const std::string &frame,
                                                double grace_sec) {
    if (player_id == 0)
        return false;
    struct Job {
        std::function<int(const std::string &)> send_frame;
        std::function<void()> close_conn;
        std::function<void(double, std::function<void()>)> run_after;
        std::function<void(std::function<void()>)> queue_on_loop;
        uint64_t connection_id = 0;
        std::string session_id;
        uint64_t player_id = 0;
    };
    std::vector<Job> jobs;
    {
        std::shared_lock<std::shared_mutex> lk(mu_);
        for (auto &kv : by_conn_) {
            const Bind &b = kv.second;
            if (b.player_id != player_id)
                continue;
            if (!session_id.empty() && b.session_id != session_id)
                continue;
            if (generation != 0 && b.generation != generation)
                continue;
            Job j;
            j.send_frame = b.send_frame;
            j.close_conn = b.close_conn;
            j.run_after = b.run_after;
            j.queue_on_loop = b.queue_on_loop;
            j.connection_id = kv.first;
            j.session_id = b.session_id;
            j.player_id = b.player_id;
            jobs.push_back(std::move(j));
        }
    }
    if (!jobs.empty())
        ServerStats::session_replace_count.fetch_add(jobs.size(), std::memory_order_relaxed);
    for (auto &j : jobs) {
        auto closer = j.close_conn;
        auto conn_id = j.connection_id;
        auto sid = j.session_id;
        auto pid = j.player_id;
        auto send = j.send_frame;
        auto run_after = j.run_after;
        auto guarded_close = [this, closer, conn_id, sid, pid]() {
            {
                std::shared_lock<std::shared_mutex> lk(mu_);
                auto it = by_conn_.find(conn_id);
                if (it == by_conn_.end() || it->second.player_id != pid)
                    return;
                if (!sid.empty() && it->second.session_id != sid)
                    return;
                // session/player 索引可能已指向新连接；仍关闭本 TCP。
                // Forget 只会在索引仍指向本 connection 时删除。
            }
            if (closer)
                closer();
        };
        auto work = [send, frame, grace_sec, run_after, guarded_close]() {
            if (frame.empty() || !send)
                ServerStats::session_replace_notify_failed.fetch_add(1, std::memory_order_relaxed);
            if (!frame.empty() && send)
                send(frame);
            if (grace_sec > 0.0 && run_after)
                run_after(grace_sec, guarded_close);
            else
                guarded_close();
        };
        if (j.queue_on_loop)
            j.queue_on_loop(std::move(work));
        else
            work();
    }
    return !jobs.empty();
}
