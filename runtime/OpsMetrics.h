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

/** 进程内运维计数（Prometheus 导出；不要求跨实例聚合）。 */
class OpsMetrics {
public:
    static OpsMetrics &Instance();

    void IncTcpConnect() { tcp_connect_.fetch_add(1, std::memory_order_relaxed); }
    void IncTcpDisconnect() { tcp_disconnect_.fetch_add(1, std::memory_order_relaxed); }
    void IncIllegalFrame() { illegal_frame_.fetch_add(1, std::memory_order_relaxed); }

    void IncLoginOk() { login_ok_.fetch_add(1, std::memory_order_relaxed); }
    void IncLoginFail() { login_fail_.fetch_add(1, std::memory_order_relaxed); }
    void IncReconnectOk() { reconnect_ok_.fetch_add(1, std::memory_order_relaxed); }
    void IncReconnectFail() { reconnect_fail_.fetch_add(1, std::memory_order_relaxed); }
    void IncRegisterOk() { register_ok_.fetch_add(1, std::memory_order_relaxed); }
    void IncRegisterFail() { register_fail_.fetch_add(1, std::memory_order_relaxed); }

    void IncFenceReject() { fence_reject_.fetch_add(1, std::memory_order_relaxed); }
    void IncDrainReject() { drain_reject_.fetch_add(1, std::memory_order_relaxed); }
    void IncPushAccepted() { push_accepted_.fetch_add(1, std::memory_order_relaxed); }
    void IncPushRejected() { push_rejected_.fetch_add(1, std::memory_order_relaxed); }
    /** reason 与 PushAdmitReason 的整数值一致，范围 1..10。 */
    void IncReliablePushReject(int reason);
    void IncPushAckOk() { push_ack_ok_.fetch_add(1, std::memory_order_relaxed); }
    void IncPushAckDuplicate() { push_ack_duplicate_.fetch_add(1, std::memory_order_relaxed); }
    void IncPushAckAheadRejected() {
        push_ack_ahead_rejected_.fetch_add(1, std::memory_order_relaxed);
    }
    void IncPushAckStaleRejected() {
        push_ack_stale_rejected_.fetch_add(1, std::memory_order_relaxed);
    }
    void IncPushAckGap() { push_ack_gap_.fetch_add(1, std::memory_order_relaxed); }
    void IncPushSendDeferred() { push_send_deferred_.fetch_add(1, std::memory_order_relaxed); }
    void IncReliableReplayPending(const char *reason);
    void IncReliableResend() { reliable_resend_.fetch_add(1, std::memory_order_relaxed); }
    void IncReliableOutboxOverflow() {
        reliable_outbox_overflow_.fetch_add(1, std::memory_order_relaxed);
    }
    void NoteReliableSendFailBytes(uint64_t bytes) {
        reliable_send_fail_bytes_.fetch_add(bytes, std::memory_order_relaxed);
        reliable_send_fail_count_.fetch_add(1, std::memory_order_relaxed);
    }
    void NoteReliableOutboxDepth(int64_t depth);
    void IncSlowReply(const char *kind);
    void IncIdentityMismatch() { identity_mismatch_.fetch_add(1, std::memory_order_relaxed); }
    void IncQueueOverload() { queue_overload_.fetch_add(1, std::memory_order_relaxed); }
    void IncCommandForbidden() { command_forbidden_.fetch_add(1, std::memory_order_relaxed); }
    void IncHelloOk() { hello_ok_.fetch_add(1, std::memory_order_relaxed); }
    void IncHelloFail() { hello_fail_.fetch_add(1, std::memory_order_relaxed); }
    void IncHeartbeatOk() { heartbeat_ok_.fetch_add(1, std::memory_order_relaxed); }
    void IncHeartbeatLimited() { heartbeat_limited_.fetch_add(1, std::memory_order_relaxed); }
    void IncHeartbeatSoftDrop() { heartbeat_soft_drop_.fetch_add(1, std::memory_order_relaxed); }
    void IncReplyGenerated() { reply_generated_.fetch_add(1, std::memory_order_relaxed); }
    void IncReplyQueueAccepted() { reply_queue_accepted_.fetch_add(1, std::memory_order_relaxed); }
    void IncReplySoftDrop() { reply_soft_drop_.fetch_add(1, std::memory_order_relaxed); }
    void IncIdleTimeout() { idle_timeout_.fetch_add(1, std::memory_order_relaxed); }
    /** 未绑定玩家的半连接超时（退潮/Hello 半途）；与 idle_timeout 分开，避免 churn 污染空闲指标。 */
    void IncUnboundTimeout() { unbound_timeout_.fetch_add(1, std::memory_order_relaxed); }
    void SetLineOccupancyTotal(int64_t n) {
        line_occupancy_total_.store(n, std::memory_order_relaxed);
    }
    void SetGhostOccupancy(int64_t n) { ghost_occupancy_.store(n, std::memory_order_relaxed); }
    void SetAoiPushBacklog(int64_t n) { aoi_push_backlog_.store(n, std::memory_order_relaxed); }
    /** 工作线程已经取走、PushBatch 还没返回的批次数。队列深度清零不代表它空闲。 */
    void SetAoiWorkerInflight(int64_t n) {
        aoi_worker_inflight_.store(n, std::memory_order_relaxed);
    }
    void SetAoiBatchOldestAgeMs(int64_t ms) {
        if (ms < 0)
            ms = 0;
        aoi_batch_oldest_age_ms_.store(ms, std::memory_order_relaxed);
    }
    void SetAoiWorkerThreads(int64_t n) {
        if (n < 0)
            n = 0;
        aoi_worker_threads_.store(n, std::memory_order_relaxed);
    }
    void SetBrpcWorkerThreads(int64_t n) {
        if (n < 0)
            n = 0;
        brpc_worker_threads_.store(n, std::memory_order_relaxed);
    }
    void AddAoiMoveShed(uint64_t n) { aoi_move_shed_.fetch_add(n, std::memory_order_relaxed); }
    void IncSafePosDeferred() { safe_pos_deferred_.fetch_add(1, std::memory_order_relaxed); }
    void IncSafePosDeferFail() { safe_pos_defer_fail_.fetch_add(1, std::memory_order_relaxed); }
    void IncMoveOverloaded() { move_overloaded_.fetch_add(1, std::memory_order_relaxed); }
    void NotePushBatch(int64_t ms) {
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
    void IncConnRateLimited() { conn_rate_limited_.fetch_add(1, std::memory_order_relaxed); }
    void IncErrorCode(const std::string &code);

    void SetOnlinePlayers(int64_t n) { online_players_.store(n, std::memory_order_relaxed); }
    void SetSessionOnlinePlayers(int64_t n) {
        session_online_players_.store(n, std::memory_order_relaxed);
    }
    void SetGatewayTcpConnections(int64_t n) {
        gateway_tcp_connections_.store(n, std::memory_order_relaxed);
    }
    int64_t gateway_tcp_connections() const {
        return gateway_tcp_connections_.load(std::memory_order_relaxed);
    }
    void AddGatewayRxBytes(uint64_t n) {
        gateway_rx_bytes_.fetch_add(n, std::memory_order_relaxed);
    }
    void AddGatewayTxBytes(uint64_t n) {
        gateway_tx_bytes_.fetch_add(n, std::memory_order_relaxed);
    }
    void AddGatewayRxFrames(uint64_t n = 1) {
        gateway_rx_frames_.fetch_add(n, std::memory_order_relaxed);
    }
    void AddGatewayTxFrames(uint64_t n = 1) {
        gateway_tx_frames_.fetch_add(n, std::memory_order_relaxed);
    }
    void SetOutboxBacklog(int64_t n) { outbox_backlog_.store(n, std::memory_order_relaxed); }
    void SetMailboxPending(int64_t n) { mailbox_pending_.store(n, std::memory_order_relaxed); }
    void SetRpcOffloadPending(int64_t slow, int64_t fast) {
        rpc_offload_pending_.store(slow, std::memory_order_relaxed);
        rpc_offload_fast_pending_.store(fast, std::memory_order_relaxed);
    }
    void IncPlacementRecoverOk() { placement_recover_ok_.fetch_add(1, std::memory_order_relaxed); }
    void IncPlacementRecoverFail() {
        placement_recover_fail_.fetch_add(1, std::memory_order_relaxed);
    }
    void IncGamedbUnknownResult() {
        gamedb_unknown_result_.fetch_add(1, std::memory_order_relaxed);
    }
    void IncLogicDiscoverNotReady() {
        logic_discover_not_ready_.fetch_add(1, std::memory_order_relaxed);
    }
    void IncLogicDiscoverFail() { logic_discover_fail_.fetch_add(1, std::memory_order_relaxed); }
    void IncLogicDiscoverEmpty() { logic_discover_empty_.fetch_add(1, std::memory_order_relaxed); }
    void IncLogicDiscoverOk() { logic_discover_ok_.fetch_add(1, std::memory_order_relaxed); }

    void IncDisconnectAccepted() { disconnect_accepted_.fetch_add(1, std::memory_order_relaxed); }
    void IncDisconnectDropped() { disconnect_dropped_.fetch_add(1, std::memory_order_relaxed); }
    void IncDisconnectRetried() { disconnect_retried_.fetch_add(1, std::memory_order_relaxed); }
    void IncDisconnectCompensated() {
        disconnect_compensated_.fetch_add(1, std::memory_order_relaxed);
    }
    void IncDisconnectFailed() { disconnect_failed_.fetch_add(1, std::memory_order_relaxed); }
    void IncKickGatewayAttempt() { kick_gateway_attempt_.fetch_add(1, std::memory_order_relaxed); }

    uint64_t logic_discover_fail() const {
        return logic_discover_fail_.load(std::memory_order_relaxed);
    }
    uint64_t logic_discover_empty() const {
        return logic_discover_empty_.load(std::memory_order_relaxed);
    }

    std::string PrometheusText() const;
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
