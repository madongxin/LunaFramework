#pragma once

/**
 * @file OpsMetrics.h
 * @brief 进程内运维计数与 Prometheus 文本导出（不要求跨实例聚合）
 *
 * 覆盖 TCP/登录/fence/推送 ACK/AOI 积压/断线补偿/Logic Discover 等。
 * Inc* 热路径用 memory_order_relaxed；Set* 为瞬时 gauge。
 * 协作：GatewayConnGuard、PushAdmit、GatewayDisconnectAsync、HealthyLogicOwners。
 */

#include <atomic>
#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

/** 调用方实际用到的方法。默认对象仍由 Instance 返回。 */
class IOpsMetrics {
public:
    virtual ~IOpsMetrics() = default;
    virtual void IncTcpConnect() = 0;
    virtual void IncTcpDisconnect() = 0;
    virtual void IncIllegalFrame() = 0;
    virtual void IncLoginOk() = 0;
    virtual void IncLoginFail() = 0;
    virtual void IncReconnectOk() = 0;
    virtual void IncReconnectFail() = 0;
    virtual void IncRegisterOk() = 0;
    virtual void IncRegisterFail() = 0;
    virtual void IncDrainReject() = 0;
    virtual void IncPushAccepted() = 0;
    virtual void IncPushRejected() = 0;
    virtual void IncReliablePushReject(int reason) = 0;
    virtual void IncPushAckOk() = 0;
    virtual void IncPushAckDuplicate() = 0;
    virtual void IncPushAckAheadRejected() = 0;
    virtual void IncPushAckStaleRejected() = 0;
    virtual void IncPushAckGap() = 0;
    virtual void IncPushSendDeferred() = 0;
    virtual void IncReliableReplayPending(const char *reason) = 0;
    virtual void IncReliableResend() = 0;
    virtual void IncReliableOutboxOverflow() = 0;
    virtual void NoteReliableSendFailBytes(uint64_t bytes) = 0;
    virtual void NoteReliableOutboxDepth(int64_t depth) = 0;
    virtual void IncSlowReply(const char *kind) = 0;
    virtual void IncIdentityMismatch() = 0;
    virtual void IncQueueOverload() = 0;
    virtual void IncCommandForbidden() = 0;
    virtual void IncHelloOk() = 0;
    virtual void IncHelloFail() = 0;
    virtual void IncHeartbeatOk() = 0;
    virtual void IncHeartbeatLimited() = 0;
    virtual void IncReplyGenerated() = 0;
    virtual void IncReplyQueueAccepted() = 0;
    virtual void IncIdleTimeout() = 0;
    virtual void IncUnboundTimeout() = 0;
    virtual void SetLineOccupancyTotal(int64_t n) = 0;
    virtual void SetGhostOccupancy(int64_t n) = 0;
    virtual void SetAoiPushBacklog(int64_t n) = 0;
    virtual void SetAoiWorkerInflight(int64_t n) = 0;
    virtual void SetAoiBatchOldestAgeMs(int64_t ms) = 0;
    virtual void SetAoiWorkerThreads(int64_t n) = 0;
    virtual void SetBrpcWorkerThreads(int64_t n) = 0;
    virtual void AddAoiMoveShed(uint64_t n) = 0;
    virtual void IncSafePosDeferred() = 0;
    virtual void IncSafePosDeferFail() = 0;
    virtual void IncMoveOverloaded() = 0;
    virtual void NotePushBatch(int64_t ms) = 0;
    virtual void IncConnRateLimited() = 0;
    virtual void IncErrorCode(const std::string &code) = 0;
    virtual void SetOnlinePlayers(int64_t n) = 0;
    virtual void SetSessionOnlinePlayers(int64_t n) = 0;
    virtual void SetGatewayTcpConnections(int64_t n) = 0;
    virtual int64_t gateway_tcp_connections() const = 0;
    virtual void AddGatewayRxBytes(uint64_t n) = 0;
    virtual void AddGatewayTxBytes(uint64_t n) = 0;
    virtual void AddGatewayRxFrames(uint64_t n = 1) = 0;
    virtual void AddGatewayTxFrames(uint64_t n = 1) = 0;
    virtual void SetOutboxBacklog(int64_t n) = 0;
    virtual void SetMailboxPending(int64_t n) = 0;
    virtual void SetRpcOffloadPending(int64_t slow, int64_t fast) = 0;
    virtual void IncPlacementRecoverOk() = 0;
    virtual void IncPlacementRecoverFail() = 0;
    virtual void IncGamedbUnknownResult() = 0;
    virtual void IncLogicDiscoverNotReady() = 0;
    virtual void IncLogicDiscoverFail() = 0;
    virtual void IncLogicDiscoverEmpty() = 0;
    virtual void IncLogicDiscoverOk() = 0;
    virtual void IncDisconnectAccepted() = 0;
    virtual void IncDisconnectDropped() = 0;
    virtual void IncDisconnectRetried() = 0;
    virtual void IncDisconnectFailed() = 0;
    virtual void IncKickGatewayAttempt() = 0;
    virtual uint64_t logic_discover_fail() const = 0;
    virtual uint64_t logic_discover_empty() const = 0;
    virtual std::string PrometheusText() const = 0;
};

/** 进程内运维计数（Prometheus 导出；不要求跨实例聚合）。 */
class OpsMetrics final : public IOpsMetrics {
public:
    static OpsMetrics &Instance();

    void IncTcpConnect() override { tcp_connect_.fetch_add(1, std::memory_order_relaxed); }
    void IncTcpDisconnect() override { tcp_disconnect_.fetch_add(1, std::memory_order_relaxed); }
    void IncIllegalFrame() override { illegal_frame_.fetch_add(1, std::memory_order_relaxed); }

    void IncLoginOk() override { login_ok_.fetch_add(1, std::memory_order_relaxed); }
    void IncLoginFail() override { login_fail_.fetch_add(1, std::memory_order_relaxed); }
    void IncReconnectOk() override { reconnect_ok_.fetch_add(1, std::memory_order_relaxed); }
    void IncReconnectFail() override { reconnect_fail_.fetch_add(1, std::memory_order_relaxed); }
    void IncRegisterOk() override { register_ok_.fetch_add(1, std::memory_order_relaxed); }
    void IncRegisterFail() override { register_fail_.fetch_add(1, std::memory_order_relaxed); }

    void IncFenceReject() { fence_reject_.fetch_add(1, std::memory_order_relaxed); }
    void IncDrainReject() override { drain_reject_.fetch_add(1, std::memory_order_relaxed); }
    void IncPushAccepted() override { push_accepted_.fetch_add(1, std::memory_order_relaxed); }
    void IncPushRejected() override { push_rejected_.fetch_add(1, std::memory_order_relaxed); }
    /** reason 与 PushAdmitReason 的整数值一致，范围 1..10。 */
    void IncReliablePushReject(int reason) override;
    void IncPushAckOk() override { push_ack_ok_.fetch_add(1, std::memory_order_relaxed); }
    void IncPushAckDuplicate() override { push_ack_duplicate_.fetch_add(1, std::memory_order_relaxed); }
    void IncPushAckAheadRejected() override {
        push_ack_ahead_rejected_.fetch_add(1, std::memory_order_relaxed);
    }
    void IncPushAckStaleRejected() override {
        push_ack_stale_rejected_.fetch_add(1, std::memory_order_relaxed);
    }
    void IncPushAckGap() override { push_ack_gap_.fetch_add(1, std::memory_order_relaxed); }
    void IncPushSendDeferred() override { push_send_deferred_.fetch_add(1, std::memory_order_relaxed); }
    void IncReliableReplayPending(const char *reason) override;
    void IncReliableResend() override { reliable_resend_.fetch_add(1, std::memory_order_relaxed); }
    void IncReliableOutboxOverflow() override {
        reliable_outbox_overflow_.fetch_add(1, std::memory_order_relaxed);
    }
    void NoteReliableSendFailBytes(uint64_t bytes) override {
        reliable_send_fail_bytes_.fetch_add(bytes, std::memory_order_relaxed);
        reliable_send_fail_count_.fetch_add(1, std::memory_order_relaxed);
    }
    void NoteReliableOutboxDepth(int64_t depth) override;
    void IncSlowReply(const char *kind) override;
    void IncIdentityMismatch() override { identity_mismatch_.fetch_add(1, std::memory_order_relaxed); }
    void IncQueueOverload() override { queue_overload_.fetch_add(1, std::memory_order_relaxed); }
    void IncCommandForbidden() override { command_forbidden_.fetch_add(1, std::memory_order_relaxed); }
    void IncHelloOk() override { hello_ok_.fetch_add(1, std::memory_order_relaxed); }
    void IncHelloFail() override { hello_fail_.fetch_add(1, std::memory_order_relaxed); }
    void IncHeartbeatOk() override { heartbeat_ok_.fetch_add(1, std::memory_order_relaxed); }
    void IncHeartbeatLimited() override { heartbeat_limited_.fetch_add(1, std::memory_order_relaxed); }
    void IncHeartbeatSoftDrop() { heartbeat_soft_drop_.fetch_add(1, std::memory_order_relaxed); }
    void IncReplyGenerated() override { reply_generated_.fetch_add(1, std::memory_order_relaxed); }
    void IncReplyQueueAccepted() override { reply_queue_accepted_.fetch_add(1, std::memory_order_relaxed); }
    void IncReplySoftDrop() { reply_soft_drop_.fetch_add(1, std::memory_order_relaxed); }
    void IncIdleTimeout() override { idle_timeout_.fetch_add(1, std::memory_order_relaxed); }
    /** 未绑定玩家的半连接超时（退潮/Hello 半途）；与 idle_timeout 分开，避免 churn 污染空闲指标。 */
    void IncUnboundTimeout() override { unbound_timeout_.fetch_add(1, std::memory_order_relaxed); }
    void SetLineOccupancyTotal(int64_t n) override {
        line_occupancy_total_.store(n, std::memory_order_relaxed);
    }
    void SetGhostOccupancy(int64_t n) override { ghost_occupancy_.store(n, std::memory_order_relaxed); }
    void SetAoiPushBacklog(int64_t n) override { aoi_push_backlog_.store(n, std::memory_order_relaxed); }
    /** 工作线程已经取走、PushBatch 还没返回的批次数。队列深度清零不代表它空闲。 */
    void SetAoiWorkerInflight(int64_t n) override {
        aoi_worker_inflight_.store(n, std::memory_order_relaxed);
    }
    void SetAoiBatchOldestAgeMs(int64_t ms) override {
        if (ms < 0)
            ms = 0;
        aoi_batch_oldest_age_ms_.store(ms, std::memory_order_relaxed);
    }
    void SetAoiWorkerThreads(int64_t n) override {
        if (n < 0)
            n = 0;
        aoi_worker_threads_.store(n, std::memory_order_relaxed);
    }
    void SetBrpcWorkerThreads(int64_t n) override {
        if (n < 0)
            n = 0;
        brpc_worker_threads_.store(n, std::memory_order_relaxed);
    }
    void AddAoiMoveShed(uint64_t n) override { aoi_move_shed_.fetch_add(n, std::memory_order_relaxed); }
    void IncSafePosDeferred() override { safe_pos_deferred_.fetch_add(1, std::memory_order_relaxed); }
    void IncSafePosDeferFail() override { safe_pos_defer_fail_.fetch_add(1, std::memory_order_relaxed); }
    void IncMoveOverloaded() override { move_overloaded_.fetch_add(1, std::memory_order_relaxed); }
    void NotePushBatch(int64_t ms) override {
        if (ms < 0)
            ms = 0;
        pushbatch_total_.fetch_add(1, std::memory_order_relaxed);
        pushbatch_ms_sum_.fetch_add(static_cast<uint64_t>(ms), std::memory_order_relaxed);
        pushbatch_last_ms_.store(ms, std::memory_order_relaxed);
        if (ms >= 200)
            pushbatch_slow_.fetch_add(1, std::memory_order_relaxed);
        pushbatch_le_inf_.fetch_add(1, std::memory_order_relaxed);
        if (ms <= 1000)
            pushbatch_le_1000_.fetch_add(1, std::memory_order_relaxed);
        if (ms <= 200)
            pushbatch_le_200_.fetch_add(1, std::memory_order_relaxed);
        if (ms <= 50)
            pushbatch_le_50_.fetch_add(1, std::memory_order_relaxed);
        if (ms <= 10)
            pushbatch_le_10_.fetch_add(1, std::memory_order_relaxed);
        if (ms <= 5)
            pushbatch_le_5_.fetch_add(1, std::memory_order_relaxed);
    }
    void IncConnRateLimited() override { conn_rate_limited_.fetch_add(1, std::memory_order_relaxed); }
    void IncErrorCode(const std::string &code) override;

    void SetOnlinePlayers(int64_t n) override { online_players_.store(n, std::memory_order_relaxed); }
    void SetSessionOnlinePlayers(int64_t n) override {
        session_online_players_.store(n, std::memory_order_relaxed);
    }
    void SetGatewayTcpConnections(int64_t n) override {
        gateway_tcp_connections_.store(n, std::memory_order_relaxed);
    }
    int64_t gateway_tcp_connections() const override {
        return gateway_tcp_connections_.load(std::memory_order_relaxed);
    }
    void AddGatewayRxBytes(uint64_t n) override {
        gateway_rx_bytes_.fetch_add(n, std::memory_order_relaxed);
    }
    void AddGatewayTxBytes(uint64_t n) override {
        gateway_tx_bytes_.fetch_add(n, std::memory_order_relaxed);
    }
    void AddGatewayRxFrames(uint64_t n = 1) override {
        gateway_rx_frames_.fetch_add(n, std::memory_order_relaxed);
    }
    void AddGatewayTxFrames(uint64_t n = 1) override {
        gateway_tx_frames_.fetch_add(n, std::memory_order_relaxed);
    }
    void SetOutboxBacklog(int64_t n) override { outbox_backlog_.store(n, std::memory_order_relaxed); }
    void SetMailboxPending(int64_t n) override { mailbox_pending_.store(n, std::memory_order_relaxed); }
    void SetRpcOffloadPending(int64_t slow, int64_t fast) override {
        rpc_offload_pending_.store(slow, std::memory_order_relaxed);
        rpc_offload_fast_pending_.store(fast, std::memory_order_relaxed);
    }
    void IncPlacementRecoverOk() override { placement_recover_ok_.fetch_add(1, std::memory_order_relaxed); }
    void IncPlacementRecoverFail() override {
        placement_recover_fail_.fetch_add(1, std::memory_order_relaxed);
    }
    void IncGamedbUnknownResult() override {
        gamedb_unknown_result_.fetch_add(1, std::memory_order_relaxed);
    }
    void IncLogicDiscoverNotReady() override {
        logic_discover_not_ready_.fetch_add(1, std::memory_order_relaxed);
    }
    void IncLogicDiscoverFail() override { logic_discover_fail_.fetch_add(1, std::memory_order_relaxed); }
    void IncLogicDiscoverEmpty() override { logic_discover_empty_.fetch_add(1, std::memory_order_relaxed); }
    void IncLogicDiscoverOk() override { logic_discover_ok_.fetch_add(1, std::memory_order_relaxed); }

    void IncDisconnectAccepted() override { disconnect_accepted_.fetch_add(1, std::memory_order_relaxed); }
    void IncDisconnectDropped() override { disconnect_dropped_.fetch_add(1, std::memory_order_relaxed); }
    void IncDisconnectRetried() override { disconnect_retried_.fetch_add(1, std::memory_order_relaxed); }
    void IncDisconnectCompensated() {
        disconnect_compensated_.fetch_add(1, std::memory_order_relaxed);
    }
    void IncDisconnectFailed() override { disconnect_failed_.fetch_add(1, std::memory_order_relaxed); }
    void IncKickGatewayAttempt() override { kick_gateway_attempt_.fetch_add(1, std::memory_order_relaxed); }

    uint64_t logic_discover_fail() const override {
        return logic_discover_fail_.load(std::memory_order_relaxed);
    }
    uint64_t logic_discover_empty() const override {
        return logic_discover_empty_.load(std::memory_order_relaxed);
    }

    std::string PrometheusText() const override;
    void AppendPrometheusSessionNet(std::ostringstream &os) const;
    void AppendPrometheusAoiPush(std::ostringstream &os) const;
    void AppendPrometheusRuntimeMisc(std::ostringstream &os) const;
    static void SetReplyStagePrometheus(std::string (*fn)());
    static void SetMapEntityCount(int64_t (*fn)());
    static void SetControlOutboxPrometheus(std::string (*fn)());
    static void SetAoiSilenceSampler(void (*fn)(std::vector<int64_t> *near,
                                                std::vector<int64_t> *far));
    static void SetConnSilenceSampler(void (*fn)(std::vector<int64_t> *per_conn));
    static void SetAoiMotionSampler(void (*fn)(int64_t *moving, int64_t *stationary,
                                               std::vector<int64_t> *interval_ms));

private:
    OpsMetrics() = default;
    void AppendConnections(std::ostringstream &os) const;
    void AppendReliablePush(std::ostringstream &os) const;
    void AppendReplies(std::ostringstream &os) const;
    void AppendOnlineAndQueues(std::ostringstream &os) const;
    void AppendPushBatch(std::ostringstream &os) const;
    void AppendGatewayTraffic(std::ostringstream &os) const;
    void AppendMovement(std::ostringstream &os) const;

    std::atomic<uint64_t> tcp_connect_{0};
    std::atomic<uint64_t> tcp_disconnect_{0};
    std::atomic<uint64_t> illegal_frame_{0};
    std::atomic<uint64_t> login_ok_{0};
    std::atomic<uint64_t> login_fail_{0};
    std::atomic<uint64_t> reconnect_ok_{0};
    std::atomic<uint64_t> reconnect_fail_{0};
    std::atomic<uint64_t> register_ok_{0};
    std::atomic<uint64_t> register_fail_{0};
    std::atomic<uint64_t> fence_reject_{0};
    std::atomic<uint64_t> drain_reject_{0};
    std::atomic<uint64_t> push_accepted_{0};
    std::atomic<uint64_t> push_rejected_{0};
    std::atomic<uint64_t> reliable_push_reject_[11]{};
    std::atomic<uint64_t> push_ack_ok_{0};
    std::atomic<uint64_t> push_ack_duplicate_{0};
    std::atomic<uint64_t> push_ack_ahead_rejected_{0};
    std::atomic<uint64_t> push_ack_stale_rejected_{0};
    std::atomic<uint64_t> push_ack_gap_{0};
    std::atomic<uint64_t> push_send_deferred_{0};
    std::atomic<uint64_t> reliable_replay_pending_[3]{};
    std::atomic<uint64_t> reliable_resend_{0};
    std::atomic<uint64_t> reliable_outbox_overflow_{0};
    std::atomic<uint64_t> reliable_send_fail_bytes_{0};
    std::atomic<uint64_t> reliable_send_fail_count_{0};
    std::atomic<int64_t> reliable_outbox_peak_{0};
    std::atomic<int64_t> reliable_outbox_current_{0};
    std::atomic<uint64_t> slow_reply_heartbeat_{0};
    std::atomic<uint64_t> slow_reply_push_ack_{0};
    std::atomic<uint64_t> identity_mismatch_{0};
    std::atomic<uint64_t> queue_overload_{0};
    std::atomic<uint64_t> command_forbidden_{0};
    std::atomic<uint64_t> hello_ok_{0};
    std::atomic<uint64_t> hello_fail_{0};
    std::atomic<uint64_t> heartbeat_ok_{0};
    std::atomic<uint64_t> heartbeat_limited_{0};
    std::atomic<uint64_t> heartbeat_soft_drop_{0};
    std::atomic<uint64_t> reply_generated_{0};
    std::atomic<uint64_t> reply_queue_accepted_{0};
    std::atomic<uint64_t> reply_soft_drop_{0};
    std::atomic<uint64_t> idle_timeout_{0};
    std::atomic<uint64_t> unbound_timeout_{0};
    std::atomic<uint64_t> conn_rate_limited_{0};
    std::atomic<int64_t> online_players_{0};
    std::atomic<int64_t> session_online_players_{0};
    std::atomic<int64_t> line_occupancy_total_{0};
    std::atomic<int64_t> ghost_occupancy_{0};
    std::atomic<int64_t> aoi_push_backlog_{0};
    std::atomic<int64_t> aoi_worker_inflight_{0};
    std::atomic<int64_t> aoi_batch_oldest_age_ms_{0};
    std::atomic<int64_t> aoi_worker_threads_{-1};
    std::atomic<int64_t> brpc_worker_threads_{-1};
    std::atomic<uint64_t> aoi_move_shed_{0};
    std::atomic<uint64_t> safe_pos_deferred_{0};
    std::atomic<uint64_t> safe_pos_defer_fail_{0};
    std::atomic<uint64_t> move_overloaded_{0};
    std::atomic<uint64_t> pushbatch_total_{0};
    std::atomic<uint64_t> pushbatch_ms_sum_{0};
    std::atomic<uint64_t> pushbatch_slow_{0};
    std::atomic<int64_t> pushbatch_last_ms_{0};
    std::atomic<uint64_t> pushbatch_le_5_{0};
    std::atomic<uint64_t> pushbatch_le_10_{0};
    std::atomic<uint64_t> pushbatch_le_50_{0};
    std::atomic<uint64_t> pushbatch_le_200_{0};
    std::atomic<uint64_t> pushbatch_le_1000_{0};
    std::atomic<uint64_t> pushbatch_le_inf_{0};
    std::atomic<int64_t> gateway_tcp_connections_{0};
    std::atomic<uint64_t> gateway_rx_bytes_{0};
    std::atomic<uint64_t> gateway_tx_bytes_{0};
    std::atomic<uint64_t> gateway_rx_frames_{0};
    std::atomic<uint64_t> gateway_tx_frames_{0};
    std::atomic<int64_t> outbox_backlog_{0};
    std::atomic<int64_t> mailbox_pending_{0};
    std::atomic<int64_t> rpc_offload_pending_{0};
    std::atomic<int64_t> rpc_offload_fast_pending_{0};
    std::atomic<uint64_t> placement_recover_ok_{0};
    std::atomic<uint64_t> placement_recover_fail_{0};
    std::atomic<uint64_t> gamedb_unknown_result_{0};
    std::atomic<uint64_t> logic_discover_not_ready_{0};
    std::atomic<uint64_t> logic_discover_fail_{0};
    std::atomic<uint64_t> logic_discover_empty_{0};
    std::atomic<uint64_t> logic_discover_ok_{0};
    std::atomic<uint64_t> disconnect_accepted_{0};
    std::atomic<uint64_t> disconnect_dropped_{0};
    std::atomic<uint64_t> disconnect_retried_{0};
    std::atomic<uint64_t> disconnect_compensated_{0};
    std::atomic<uint64_t> disconnect_failed_{0};
    std::atomic<uint64_t> kick_gateway_attempt_{0};
};
