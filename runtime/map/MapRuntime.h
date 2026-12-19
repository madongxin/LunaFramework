#pragma once

/**
 * @file MapRuntime.h
 * @brief 本进程地图实例运行时：进图/移动/AOI 兴趣与推送批
 *
 * 持有 map_instance_id → InstanceState（实体、格子、visible/watchers、ENTER/LEAVE 补发）。
 * Enter/Move/Leave/Disconnect 产出 AoiPushBatch，由上层经 Gateway Push 下发；
 * NoteAoiWrite 仅表示进了网关发送缓冲，不是内核写完或客户端 ACK。
 *
 * 协作：MapStaticData 只读网格；MapInstanceRegistry 管 Claim/lease；AOI 模块管发送序与门控。
 * 约束：maps_/player_map_ 用 mu_；单图 AOI 扫描持 InstanceState::mu，不跨图持锁。
 */

#include "AoiEvidence.h"
#include "MapStaticData.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

enum class MapMoveReject {
    Ok = 0,
    NotOnMap,
    NotFinite,
    OutOfBounds,
    Unwalkable,
    TooFast,
    StaleSeq,
    Disconnected,
};

struct MapEntity {
    uint64_t player_id = 0;
    std::string player_name;
    float x = 0;
    float y = 0;
    float z = 0;
    float yaw = 0;
    int32_t hp = 0;
    int32_t max_hp = 0;
    uint32_t hero_id = 0;
    uint32_t profession_id = 1;
    uint64_t state_seq = 0;
    bool connected = true;
    std::string gateway_instance_id;
    std::string session_id;
    uint64_t last_client_seq = 0;
    int64_t last_move_server_ms = 0;
    int64_t last_displace_ms = 0;
    int64_t disconnected_ms = 0;
    int64_t last_client_time_ms = 0;
    float move_speed = 10.f;
    float vx = 0;
    float vz = 0;
    int64_t move_start_ms = 0;
    uint64_t membership_epoch = 0;
    // 别人看见的位置。大步移动时权威点先到终点，呈现点沿速度走过去，避免一帧离开视野。
    float aoi_x = 0;
    float aoi_z = 0;
    bool aoi_live = false;
    /** 上次呈现推进的墙钟。步进必须用真实 Δt，才能和外推 pred（也用墙钟）对齐。 */
    int64_t last_present_ms = 0;
    float PresentedX() const { return aoi_live ? aoi_x : x; }
    float PresentedZ() const { return aoi_live ? aoi_z : z; }
};

struct AoiRecipientEvent {
    uint64_t recipient_id = 0;
    std::string gateway_instance_id;
    std::string session_id;
    int op = 0;  // 1=ENTER 2=MOVE 3=LEAVE
    MapEntity snapshot;
    uint64_t notify_version = 0;
};

struct AoiPushBatch {
    uint64_t map_instance_id = 0;
    int64_t enqueued_ms = 0;
    std::vector<AoiRecipientEvent> events;
};

    /**
     * 全量快照用的兴趣集合，与 AOI 推送的 VisibleIds 同一套规则。
     * 不读 visible_targets 缓存（那份可能还没写上人），也不用分线人数。
     * ready=false 时调用方必须回可重试错误，不能把 interest 空列表当成“周围没人”。
     */
    struct FullView {
        bool ready = false;
        MapEntity self;
        std::vector<MapEntity> interest;
        uint64_t map_instance_id = 0;
        float radius_m = 32.f;
        float cell_m = 0.f;
        int radius_cells = 0;
        size_t cache_n = 0;
        const char *step = "not_on_map";
    };

/** 调用方实际用到的方法。默认对象仍由 Instance 返回。 */
class IMapRuntime {
public:
    virtual ~IMapRuntime() = default;
    virtual void SetViewRadiusCells(int n) = 0;
    virtual int max_visible() const = 0;
    virtual void ResetClientSeq(uint64_t player_id) = 0;
    virtual bool Enter(uint64_t map_instance_id, std::shared_ptr<const MapStaticData> data,
               MapEntity entity, MapEntity *self_out, std::vector<MapEntity> *aoi_snapshot,
               AoiPushBatch *pushes, std::string *err, int view_radius_cells = -1,
               int max_visible = -1) = 0;
    virtual bool Unload(uint64_t map_instance_id) = 0;
    virtual MapMoveReject Move(uint64_t map_instance_id, uint64_t player_id, float x, float y, float z,
                       float yaw, uint64_t client_seq, int64_t now_ms, MapEntity *confirmed,
                       AoiPushBatch *pushes, std::string *err_code, bool ignore_speed = false,
                       int64_t client_time_ms = 0) = 0;
    virtual bool Leave(uint64_t map_instance_id, uint64_t player_id, AoiPushBatch *pushes) = 0;
    virtual void LeaveAll(uint64_t player_id, AoiPushBatch *pushes) = 0;
    virtual bool Disconnect(uint64_t player_id, AoiPushBatch *pushes) = 0;
    virtual size_t ExpireDisconnected(int64_t grace_ms, AoiPushBatch *pushes) = 0;
    virtual bool Reconnect(uint64_t player_id, const std::string &gateway_instance_id,
                   const std::string &session_id, MapEntity *self_out,
                   std::vector<MapEntity> *aoi_snapshot, AoiPushBatch *pushes) = 0;
    virtual size_t DropExcept(uint64_t map_instance_id, const std::unordered_set<uint64_t> &keep,
                      AoiPushBatch *pushes) = 0;
    virtual bool HasPlayer(uint64_t map_instance_id, uint64_t player_id) const = 0;
    virtual uint64_t PlayerMap(uint64_t player_id) const = 0;
    virtual bool SnapshotView(uint64_t player_id, MapEntity *self_out, std::vector<MapEntity> *aoi_snapshot,
                      uint64_t *map_instance_id) const = 0;
    virtual void CopyVisibleSets(std::vector<std::pair<uint64_t, std::vector<uint64_t>>> *out) const = 0;
    virtual bool CollectFullView(uint64_t player_id, FullView *out) const = 0;
    virtual std::vector<uint64_t> ListPlayers() const = 0;
    virtual bool ViewerConnected(uint64_t player_id) const = 0;
    virtual int TotalEntityCount() const = 0;
    virtual void CopyMotionCounts(int64_t *moving, int64_t *stationary) const = 0;
    virtual void AdvancePresented(std::vector<AoiPushBatch> *batches) = 0;
    virtual void NoteAoiWrite(uint64_t viewer_id, uint64_t subject_id, int op, bool ok, uint64_t version) = 0;
};

class MapRuntime final : public IMapRuntime {
public:
    using FullView = ::FullView;
    static MapRuntime &Instance();

    /** 默认 AOI 视距（格）；新实例创建时采用，已存在实例不改。 */
    void SetViewRadiusCells(int n) override;
    int view_radius_cells() const { return view_radius_; }
    /** 新实例冻结的可见人数上限；已创建实例不随后续调用改变。范围 1..200。 */
    void SetMaxVisible(int n);
    int max_visible() const override { return max_visible_; }

    /** EnterMap / 重连之后把移动序号窗口清零，下一个合法 seq 从 1 起。 */
    void ResetClientSeq(uint64_t player_id) override;
    /**
     * 玩家进入地图实例：登记实体、建格子索引、刷新周围兴趣并产出 ENTER 推送。
     * view_radius_cells/max_visible <0 时用进程默认；失败时经 err 返回原因。
     */
    bool Enter(uint64_t map_instance_id, std::shared_ptr<const MapStaticData> data,
               MapEntity entity, MapEntity *self_out, std::vector<MapEntity> *aoi_snapshot,
               AoiPushBatch *pushes, std::string *err, int view_radius_cells = -1,
               int max_visible = -1) override;
    /** 关闭已回收实例（空线/空本 CLOSED）；有实体时拒绝。 */
    bool Unload(uint64_t map_instance_id) override;
    /**
     * 权威移动校验与 AOI 刷新。
     * 校验可行走/速度/seq；成功写 confirmed 并往 pushes 填 MOVE/ENTER/LEAVE。
     * ignore_speed 仅测试或传送路径使用。
     */
    MapMoveReject Move(uint64_t map_instance_id, uint64_t player_id, float x, float y, float z,
                       float yaw, uint64_t client_seq, int64_t now_ms, MapEntity *confirmed,
                       AoiPushBatch *pushes, std::string *err_code, bool ignore_speed = false,
                       int64_t client_time_ms = 0) override;
    /** 主动离图：删实体、通知观察者 LEAVE。 */
    bool Leave(uint64_t map_instance_id, uint64_t player_id, AoiPushBatch *pushes) override;
    /** 玩家从所有本地图离开（切图/下线清理）。 */
    void LeaveAll(uint64_t player_id, AoiPushBatch *pushes) override;
    /**
     * 标记断线：实体暂留宽限窗口，connected=false；周围可收到状态变化。
     * 与 Leave 不同——宽限内 Reconnect 可恢复。
     */
    bool Disconnect(uint64_t player_id, AoiPushBatch *pushes) override;
    /** 宽限到期后删掉断线实体，并再给周围还在线的人发一次 LEAVE。 */
    size_t ExpireDisconnected(int64_t grace_ms, AoiPushBatch *pushes) override;
    bool Reconnect(uint64_t player_id, const std::string &gateway_instance_id,
                   const std::string &session_id, MapEntity *self_out,
                   std::vector<MapEntity> *aoi_snapshot, AoiPushBatch *pushes) override;

    /**
     * 删掉不在 keep 里的实体并发 LEAVE。
     * 宽限到期只清 Redis occ、不 Leave 时，内存里的 bot 会进下一次 EnterMap 快照。
     */
    size_t DropExcept(uint64_t map_instance_id, const std::unordered_set<uint64_t> &keep,
                      AoiPushBatch *pushes) override;
    bool HasPlayer(uint64_t map_instance_id, uint64_t player_id) const override;
    uint32_t ConnectedCount(uint64_t map_instance_id) const;
    /** 本实例里除 except_player 以外的人的 XZ。人是一个一个进的，用来躲开已经落下去的点。 */
    void CollectXz(uint64_t map_instance_id, uint64_t except_player,
                   std::vector<std::pair<float, float>> *out) const;
    struct MapRecipient {
        uint64_t player_id = 0;
        std::string gateway_instance_id;
        std::string session_id;
        float x = 0.0f;
        float z = 0.0f;
    };
    /** 返回当前地图实例所有在线玩家收件路由与坐标（供战斗事件定向推送）。 */
    void ListMapRecipients(uint64_t map_instance_id, std::vector<MapRecipient> *out) const;
    /** 仅返回当前 AOI 可见集合中包含 entity_id 的在线观察者（可选包含自身），避免不可见施法者广播幽灵特效。 */
    void ListEntityWatchers(uint64_t map_instance_id, uint64_t entity_id,
                            std::vector<MapRecipient> *out, bool include_self = true) const;
    /** 玩家在图期间切换角色外观/职业：更新 MapEntity 并向当前可见观察者生成一次 ENTER 刷新。 */
    bool UpdateEntityIdentity(uint64_t player_id, uint32_t hero_id, uint32_t profession_id,
                              AoiPushBatch *pushes);
    uint64_t PlayerMap(uint64_t player_id) const override;
    bool SnapshotView(uint64_t player_id, MapEntity *self_out, std::vector<MapEntity> *aoi_snapshot,
                      uint64_t *map_instance_id) const override;
    /** 管理接口用。复制每个观察者当前的可见实体，不改兴趣。 */
    void CopyVisibleSets(std::vector<std::pair<uint64_t, std::vector<uint64_t>>> *out) const override;

    bool CollectFullView(uint64_t player_id, FullView *out) const override;
    std::vector<uint64_t> ListPlayers() const override;
    /** 管理口拆 pending 用。断线后实体还在，connected 为 false。 */
    bool ViewerConnected(uint64_t player_id) const override;
    int TotalEntityCount() const override;
    // 仅供测试使用
    void ClearForTest();
    /** 测试里推进服务器时钟。0 表示用真实单调钟。 */
    static void SetNowMsForTest(int64_t ms);
    int LeavePendingCountForTest(uint64_t viewer_id) const;
    /** 最近 5 秒内坐标变过的算移动，其余在线实体算静止。没有人时两个输出都是 0。 */
    void CopyMotionCounts(int64_t *moving, int64_t *stationary) const override;
    /** 把大步移动的呈现点朝权威坐标推进 0.2 秒，并补上因此产生的进出视野。 */
    void AdvancePresented(std::vector<AoiPushBatch> *batches) override;
    /**
     * 网关接受 ENTER/LEAVE 之后回调。
     * ok 表示这一帧进了网关的应用发送缓冲，或当场 write 返回成功。
     * 它不是内核写完，也不是客户端 ACK。逻辑进程没有每个 AOI 帧的内核完成回调，所以没有改成内核确认。
     * 200ms 入队超时后回调仍可能写出。没确认的 ENTER 和 LEAVE 都会再发；客户端应忽略删除一个已经不存在的实体。
     * 更新的 ENTER 记下更大的版本后，更老的 LEAVE 在交给网关之前丢掉。
     */
    void NoteAoiWrite(uint64_t viewer_id, uint64_t subject_id, int op, bool ok, uint64_t version) override;

private:
    MapRuntime() = default;

    struct InstanceState {
        mutable std::mutex mu;
        std::shared_ptr<const MapStaticData> data;
        std::unordered_map<uint64_t, MapEntity> entities;
        std::unordered_map<uint64_t, std::unordered_set<uint64_t>> cells;
        // viewer -> targets this viewer currently subscribes to (cap applied here).
        std::unordered_map<uint64_t, std::unordered_set<uint64_t>> visible_targets;
        // target -> viewers who subscribed to that target. MOVE uses this, not the mover's own set.
        std::unordered_map<uint64_t, std::unordered_set<uint64_t>> watchers;
        // 离开后 LEAVE 还没被网关确认。按 1s、2s、4s、最大 5s 退避，直到确认、断线、回到视野或超过总时长。
        struct LeaveAgain {
            int64_t first_ms = 0;
            int64_t last_ms = 0;
            uint64_t version = 0;
            int tries = 0;
            MapEntity snap;
        };
        std::unordered_map<uint64_t, std::unordered_map<uint64_t, LeaveAgain>> leave_again;
        // 同一个观察者的 LEAVE 补发。上次写失败或未发送字节超过 16KB 时按这个时间退避，上限 30 秒。
        struct LeaveBackoff {
            int64_t next_ms = 0;
            int streak = 0;
        };
        std::unordered_map<uint64_t, LeaveBackoff> leave_backoff;
        // 进入后 ENTER 还没被网关确认。退避再发，直到确认、断线、离开视野或超过总时长。
        std::unordered_map<uint64_t, std::unordered_map<uint64_t, LeaveAgain>> enter_again;
        // subject -> viewer -> 已经交给网关的最新 ENTER/LEAVE 版本。更老的 LEAVE 不再发。
        std::unordered_map<uint64_t, std::unordered_map<uint64_t, uint64_t>> interest_version;
        uint64_t next_leave_version = 1;
        enum class AoiPending : uint8_t { None = 0, Enter = 1, Leave = 2 };
        struct NotifiedItem {
            uint64_t version = 0;
            AoiPending pending = AoiPending::None;
            int64_t since_ms = 0;
        };
        // 观察者 -> 实体。pending=Leave 表示客户端还应删掉，网关还没写入。
        std::unordered_map<uint64_t, std::unordered_map<uint64_t, NotifiedItem>> notified;
        std::unordered_map<uint64_t, std::unordered_map<uint64_t, int64_t>> last_left_ms;
        struct MoveNotify {
            int64_t ms = 0;
            float x = 0;
            float z = 0;
            float vx = 0;
            float vz = 0;
            int64_t move_start_ms = 0;
            bool has = false;
        };
        // watcher -> target -> 上次发出的 MOVE。外推关掉时只用 ms、x、z。
        std::unordered_map<uint64_t, std::unordered_map<uint64_t, MoveNotify>> move_notify_ms;
        // 该实体已经发出的 AOI 事件时间。下一条不能更早，同一条 state_seq 沿途也要往前走。
        std::unordered_map<uint64_t, int64_t> last_aoi_event_ms;
        int view_radius = -1;
        int max_visible = 200;  // frozen when the instance is created
        uint64_t epoch = 0;
        uint64_t cell_epoch = 1;
        std::atomic<bool> unloaded{false};
        std::atomic<int> entity_count{0};
    };

    static uint64_t CellKey(int cx, int cz);
    static int64_t NowMs();
    std::unordered_set<uint64_t> VisibleIds(const InstanceState &st, const MapEntity &e) const;
    std::vector<uint64_t> NeighborhoodIds(const InstanceState &st, float x, float z) const;
    void ForgetViewer(InstanceState *st, uint64_t viewer_id);
    // silent_viewer updates indexes but does not receive ENTER/LEAVE (enter snapshot covers them).
    // mover_id != 0 emits MOVE to viewers who already subscribed and still subscribe.
    void RefreshViewers(InstanceState *st, const std::vector<uint64_t> &viewer_ids,
                        uint64_t mover_id, uint64_t silent_viewer, uint64_t map_instance_id,
                        AoiPushBatch *pushes);
    void RemovePlayerInterest(InstanceState *st, uint64_t map_instance_id, uint64_t player_id,
                              AoiPushBatch *pushes, bool erase_entity);
    void FillSnapshot(const InstanceState &st, uint64_t viewer_id,
                      std::vector<MapEntity> *aoi_snapshot) const;
    void PlaceInCell(InstanceState *st, const MapEntity &e);
    void RemoveFromCell(InstanceState *st, const MapEntity &e);
    void EmitTo(InstanceState *st, AoiPushBatch *pushes, uint64_t map_id,
                const MapEntity &recipient, int op, const MapEntity &snapshot);
    void RememberLeave(InstanceState *st, AoiPushBatch *batch, const MapEntity &subject,
                       int64_t now_ms);
    void StampEnter(InstanceState *st, AoiPushBatch *batch, const MapEntity &subject);
    void RetryPendingLeaves(InstanceState *st, uint64_t map_id, int64_t now_ms,
                            AoiPushBatch *batch);
    /** 从补发队列删掉这一对时，同时删掉证据表里的同一对。 */
    void DropPendingLeave(InstanceState *st, uint64_t viewer, uint64_t subject,
                          AoiLeaveDropReason reason);
    void RetryPendingEnters(InstanceState *st, uint64_t map_id, int64_t now_ms,
                            AoiPushBatch *batch);
    void SyncVisibleSubject(InstanceState *st, MapEntity &subject, int64_t now_ms, uint64_t map_id,
                            AoiPushBatch *batch);
    void SyncSubjectUnified(InstanceState *st, MapEntity &subject, int64_t now_ms, uint64_t map_id,
                            AoiPushBatch *batch);
    void SyncPresentedPose(InstanceState *st, MapEntity &subject, int64_t now_ms, uint64_t map_id,
                           AoiPushBatch *batch);
    void AdvancePresentedMap(const std::pair<uint64_t, std::shared_ptr<InstanceState>> &item,
                             std::vector<AoiPushBatch> *batches, int64_t *pending_n,
                             std::vector<int64_t> *leave_ages, std::vector<int64_t> *visible_counts,
                             bool *scanned);
    void PublishPresentScanStats(int64_t pending_n, std::vector<int64_t> leave_ages,
                                 std::vector<int64_t> visible_counts);
    std::unordered_set<uint64_t> DesiredVisible(const InstanceState &st,
                                                const MapEntity &viewer) const;
    std::vector<uint64_t> NeighborhoodIdsRadius(const InstanceState &st, float x, float z,
                                                int radius) const;
    bool InCellRadius(const InstanceState &st, float x0, float z0, float x1, float z1,
                      int radius) const;
    /** 允许发 MOVE 时会写 subject.last_present_ms / aoi，与外推 rec 对齐（C1c/C1d）。 */
    bool AllowMoveAoi(InstanceState *st, const MapEntity &watcher, MapEntity &subject,
                      int64_t now_ms);
    // Move / AllowMoveAoi 拆出的私有步骤
    struct MoveWork {
        float want_x = 0, want_y = 0, want_z = 0, yaw = 0;
        float old_x = 0, old_z = 0, step_dist = 0, dt = 0;
        int64_t t1 = 0;
        bool route = false, clamped = false, walked_slide = false, glide = false, displaced = false;
        int old_cx = 0, old_cz = 0, new_cx = 0, new_cz = 0;
    };
    bool AllowMoveAoiByExtrapolation(InstanceState *st, const MapEntity &watcher,
                                     MapEntity &subject, int64_t now_ms, float dist2);
    bool AllowMoveAoiByInterval(MapEntity &subject, InstanceState::MoveNotify &rec, int64_t now,
                                float dist2);
    MapMoveReject ResolveMoveDestination(InstanceState *st, MapEntity &e, float x, float y, float z,
                                         float yaw, bool ignore_speed, int64_t t1,
                                         int64_t client_time_ms, MoveWork *work,
                                         std::string *err_code);
    void ApplyAcceptedMovePose(InstanceState *st, MapEntity &e, uint64_t client_seq,
                               int64_t client_time_ms, MoveWork *work);
    bool EvaluateMembershipStable(InstanceState *st, MapEntity &e, uint64_t player_id,
                                  const MoveWork &work, std::vector<uint64_t> *neigh);
    void PublishMoveAoiEvents(InstanceState *st, MapEntity &e, uint64_t map_instance_id,
                              uint64_t player_id, const MoveWork &work, bool membership_stable,
                              const std::vector<uint64_t> &neigh, AoiPushBatch *pushes);

    int ResolvedRadius(const InstanceState &st) const;
    /** 锁等待记在构造前，持锁时间记在析构。调用方只把它当作用域锁。 */
    class InstLock {
    public:
        InstLock() = default;
        explicit InstLock(std::unique_lock<std::mutex> lk);
        InstLock(InstLock &&o) noexcept;
        InstLock &operator=(InstLock &&o) noexcept;
        bool owns_lock() const { return live_; }
        void unlock() { Release(); }
        ~InstLock();
        InstLock(const InstLock &) = delete;
        InstLock &operator=(const InstLock &) = delete;

    private:
        void Release() noexcept;
        std::unique_lock<std::mutex> lk_;
        std::chrono::steady_clock::time_point held_at_{};
        bool live_ = false;
    };
    InstLock LockInst(const std::shared_ptr<InstanceState> &st) const;
    // Registry only. Does not take the instance lock.
    bool PublishPlayer(uint64_t player_id, uint64_t map_instance_id,
                       const std::shared_ptr<InstanceState> &st);
    void RetireIfEmpty(uint64_t map_instance_id, const std::shared_ptr<InstanceState> &st);

    mutable std::mutex mu_;  // maps_ + player_map_ only; not held across AOI scans
    int view_radius_ = 2;
    int max_visible_ = 200;
    uint64_t next_epoch_ = 1;
    std::unordered_map<uint64_t, std::shared_ptr<InstanceState>> maps_;
    std::unordered_map<uint64_t, uint64_t> player_map_;
};
