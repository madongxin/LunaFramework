#pragma once

/**
 * @file AoiViewerPose.h
 * @brief Gateway 侧观察者权威坐标维护与 AOI V2 近/远分层判定。
 *
 * 设计要点：
 * 1. 仅接受服务端权威响应（EnterMapRsp / MoveRsp / FullStateSnapshotRsp / RespawnRsp）
 *    更新观察者坐标，绝不信任客户端未经校验的请求坐标；
 * 2. 通过 generation / map_instance_id / state_seq / route_version 防止旧连接、旧地图
 *    或乱序迟到的异步回包覆盖当前权威坐标；
 * 3. 坐标未知时安全回退到近层（layer = 1），保持原有兼容路径；
 * 4. 配套低开销无锁原子指标，供 Prometheus 监控真实分层命中情况。
 */

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <ostream>

enum class AoiLayerDecision : int {
    Near = 0,
    Far = 1,
    UnknownViewer = 2,
    Self = 3,
    Count = 4
};

enum class AoiViewerPoseSource : int {
    EnterMap = 0,
    Move = 1,
    Snapshot = 2,
    Respawn = 3,
    LeaveMap = 4,
    RouteSwitch = 5,
    SelfAoi = 6,
    Count = 7
};

/** 经服务端权威响应提取的观察者坐标更新载体（轻量 POD，可跨线程按值传递到 EventLoop）。 */
struct AoiViewerPoseUpdate {
    AoiViewerPoseSource source = AoiViewerPoseSource::Move;
    bool clear_only = false;       ///< true 表示清除坐标（如 LeaveMap）
    bool reset_seq = false;        ///< true 表示允许重置地图与 state_seq（如 EnterMap / Snapshot）
    uint64_t map_instance_id = 0;  ///< 权威响应所属地图实例 ID（0 表示沿用当前地图）
    uint64_t state_seq = 0;        ///< 权威位置状态序号（用于拦截迟到旧回包）
    uint64_t route_version = 0;    ///< 路由版本号（0 表示不校验）
    float x = 0.0f;
    float z = 0.0f;
};

namespace aoi_layer_metrics {

inline constexpr const char *kDecisionNames[] = {"near", "far", "unknown_viewer", "self"};
static_assert(sizeof(kDecisionNames) / sizeof(*kDecisionNames) ==
                  static_cast<size_t>(AoiLayerDecision::Count),
              "decision names size mismatch");

inline constexpr const char *kSourceNames[] = {
    "enter_map", "move", "snapshot", "respawn", "leave_map", "route_switch", "self_aoi"};
static_assert(sizeof(kSourceNames) / sizeof(*kSourceNames) ==
                  static_cast<size_t>(AoiViewerPoseSource::Count),
              "source names size mismatch");

inline std::atomic<uint64_t> classify[static_cast<size_t>(AoiLayerDecision::Count)]{};
inline std::atomic<uint64_t> pose_updates[static_cast<size_t>(AoiViewerPoseSource::Count)]{};
inline std::atomic<uint64_t> pose_rejected{0};

inline void NoteClassify(AoiLayerDecision d) {
    const int idx = static_cast<int>(d);
    if (idx >= 0 && idx < static_cast<int>(AoiLayerDecision::Count))
        classify[idx].fetch_add(1, std::memory_order_relaxed);
}

inline void NotePoseUpdate(AoiViewerPoseSource s) {
    const int idx = static_cast<int>(s);
    if (idx >= 0 && idx < static_cast<int>(AoiViewerPoseSource::Count))
        pose_updates[idx].fetch_add(1, std::memory_order_relaxed);
}

inline void NotePoseRejected() { pose_rejected.fetch_add(1, std::memory_order_relaxed); }

inline void ResetForTest() {
    for (auto &c : classify)
        c.store(0, std::memory_order_relaxed);
    for (auto &u : pose_updates)
        u.store(0, std::memory_order_relaxed);
    pose_rejected.store(0, std::memory_order_relaxed);
}

inline void Export(std::ostream &os) {
    os << "# HELP lunaserver_aoi_layer_classify_total AOI V2 MOVE layer classification decisions.\n"
          "# TYPE lunaserver_aoi_layer_classify_total counter\n";
    for (int i = 0; i < static_cast<int>(AoiLayerDecision::Count); ++i) {
        os << "lunaserver_aoi_layer_classify_total{result=\"" << kDecisionNames[i] << "\"} "
           << classify[i].load(std::memory_order_relaxed) << "\n";
    }
    os << "# HELP lunaserver_aoi_viewer_pose_updates_total Authoritative viewer pose updates applied on gateway.\n"
          "# TYPE lunaserver_aoi_viewer_pose_updates_total counter\n";
    for (int i = 0; i < static_cast<int>(AoiViewerPoseSource::Count); ++i) {
        os << "lunaserver_aoi_viewer_pose_updates_total{source=\"" << kSourceNames[i] << "\"} "
           << pose_updates[i].load(std::memory_order_relaxed) << "\n";
    }
    os << "# HELP lunaserver_aoi_viewer_pose_rejected_total Stale or mismatched viewer pose updates rejected on gateway.\n"
          "# TYPE lunaserver_aoi_viewer_pose_rejected_total counter\n"
       << "lunaserver_aoi_viewer_pose_rejected_total "
       << pose_rejected.load(std::memory_order_relaxed) << "\n";
}

}  // namespace aoi_layer_metrics

/** 单连接观察者的权威坐标与版本保护状态（由所属 MoveCoalesceSlot::mu 保护）。 */
struct AoiViewerPose {
    bool known = false;
    float x = 0.0f;
    float z = 0.0f;
    uint64_t map_instance_id = 0;
    uint64_t state_seq = 0;
    uint64_t generation = 0;
    uint64_t route_version = 0;

    /** 仅清除位置与地图序号，保留当前连接代次。 */
    void Clear() {
        known = false;
        x = 0.0f;
        z = 0.0f;
        map_instance_id = 0;
        state_seq = 0;
        route_version = 0;
    }

    /** 重连或复用连接绑定新会话时调用：清除旧会话坐标并写入新代次。 */
    void ResetForConnection(uint64_t new_generation) {
        Clear();
        generation = new_generation;
    }

    /** 切线/传送门切换地图实例时清除旧地图坐标，防止跨图误算距离。 */
    bool ApplyRouteSwitch(uint64_t new_map_instance_id, uint64_t new_route_version) {
        if (new_route_version != 0 && route_version != 0 && new_route_version < route_version)
            return false;
        const bool map_changed =
            new_map_instance_id != 0 && map_instance_id != 0 && new_map_instance_id != map_instance_id;
        if (new_route_version > route_version)
            route_version = new_route_version;
        if (map_changed) {
            known = false;
            x = 0.0f;
            z = 0.0f;
            state_seq = 0;
            map_instance_id = new_map_instance_id;
            return true;
        }
        if (new_map_instance_id != 0 && map_instance_id == 0)
            map_instance_id = new_map_instance_id;
        return false;
    }

    /**
     * @brief 应用一条服务端权威坐标更新。
     * @param moved_dist_sq 若非空：新建立坐标时写 -1.0f，已有坐标更新时写位移平方（m^2）。
     * @return true 表示被接受并生效；false 表示旧代次/旧地图/旧序号/非法坐标被拦截。
     */
    bool ApplyAuthoritativePose(const AoiViewerPoseUpdate &u, uint64_t conn_generation,
                                float *moved_dist_sq = nullptr) {
        if (moved_dist_sq)
            *moved_dist_sq = 0.0f;
        if (generation != 0 && conn_generation != 0 && conn_generation < generation)
            return false;
        if (conn_generation != 0 && conn_generation > generation)
            ResetForConnection(conn_generation);
        else if (generation == 0 && conn_generation != 0)
            generation = conn_generation;

        if (u.clear_only) {
            const bool had = known;
            Clear();
            if (moved_dist_sq)
                *moved_dist_sq = had ? -1.0f : 0.0f;
            return true;
        }
        if (!std::isfinite(u.x) || !std::isfinite(u.z))
            return false;
        if (u.route_version != 0 && route_version != 0 && u.route_version < route_version)
            return false;
        if (u.map_instance_id != 0 && map_instance_id != 0 && u.map_instance_id != map_instance_id) {
            if (!u.reset_seq)
                return false;
            known = false;
            state_seq = 0;
        }
        if (!u.reset_seq && known && u.state_seq != 0 && state_seq != 0 && u.state_seq < state_seq)
            return false;

        if (moved_dist_sq) {
            if (!known) {
                *moved_dist_sq = -1.0f;
            } else {
                const float dx = u.x - x;
                const float dz = u.z - z;
                *moved_dist_sq = dx * dx + dz * dz;
            }
        }
        x = u.x;
        z = u.z;
        known = true;
        if (u.map_instance_id != 0)
            map_instance_id = u.map_instance_id;
        if (u.route_version > route_version)
            route_version = u.route_version;
        if (u.reset_seq)
            state_seq = u.state_seq;
        else if (u.state_seq > state_seq)
            state_seq = u.state_seq;
        return true;
    }

    /**
     * @brief 判定目标实体的 AOI 移动分层：1 = 近层/本人，0 = 远层。
     * 边界语义：欧氏距离 <= near_meters 为近层，严格 > near_meters 为远层。
     */
    int ClassifyEntityLayer(uint64_t viewer_id, uint64_t entity_id, bool has_pos, float ex,
                            float ez, bool layers_enabled, float near_meters,
                            AoiLayerDecision *decision_out = nullptr) const {
        auto finish = [&](int layer, AoiLayerDecision d) {
            if (decision_out)
                *decision_out = d;
            return layer;
        };
        if (viewer_id != 0 && entity_id == viewer_id)
            return finish(1, AoiLayerDecision::Self);
        if (!layers_enabled)
            return finish(1, AoiLayerDecision::Near);
        if (viewer_id == 0 || !known)
            return finish(1, AoiLayerDecision::UnknownViewer);
        if (!has_pos || !std::isfinite(ex) || !std::isfinite(ez))
            return finish(1, AoiLayerDecision::Near);
        const float dx = ex - x;
        const float dz = ez - z;
        const float r = near_meters > 0.0f ? near_meters : 32.0f;
        if (dx * dx + dz * dz > r * r)
            return finish(0, AoiLayerDecision::Far);
        return finish(1, AoiLayerDecision::Near);
    }
};
