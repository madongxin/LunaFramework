#pragma once

/**
 * @file AoiMoveCoalesceLedger.h
 * @brief 每连接纯 MOVE 合并账本：Offer/Pick/字节预算与 near/far 配额
 *
 * 槽是唯一事实来源，发出去的帧只是可丢弃快照。ENTER/LEAVE 须 Forget。
 * NoteControlWire 计入控制帧占用，位置额度相应减少；EGRESS_ENFORCE 时字节配额为硬上限。
 * 协作：AoiOutboundOrder、Gateway 出口发送、MoveSendConfig。
 */

#include "AoiEvidence.h"
#include "AoiMovePolicy.h"
#include "MoveSendConfig.h"
#include "MoveExperiments.h"
#include "NetIoEnvConfig.h"
#include "NearMoveStats.h"
#include "ServerStats.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <unordered_map>
#include <vector>

struct AoiMoveStamp {
    uint64_t entity_id = 0;
    uint64_t state_seq = 0;
};

/**
 * 位置包现在带上名字和血量，避免客户端把缺省的 0 画成 0/0 后停住。
 * 原来 40 人一帧约 38 字节/人。名字和 hp、max_hp 大约再加 14 字节。
 */
constexpr int kAoiMoveEventBytes = 52;
/** 带 vx、vz、move_start_ms 的粗算字节。待压测校准。预算不提高，估大只会少发。 */
constexpr int kAoiMoveExtrapEventBytes = 58;
/**
 * 一个 TCP 小段的线上开销：以太网头 14 + IPv4 头 20 + TCP 头 20 + 12 字节选项/填充余量。
 * 预算按 payload + 这个常量记账，避免 54 字节小帧把真实流量算少。
 */
constexpr int kOnWireHeaderBytes = 66;
constexpr int kNearQuotaPercent = 60;
constexpr int kBatchMinEvents = 8;
constexpr int kNearHardSilenceMs = 3000;  // 待压测校准
constexpr int kFarHardSilenceMs = 15000;  // 待压测校准
constexpr int kBudgetReservePercent = 10;

/**
 * 一条连接上的 MOVE 合并账本。槽是唯一事实来源，发出去的帧只是一份可丢弃的快照。
 * legacy_restore=true 复现修复前的行为：写出不回写账本，被替换的人下一轮仍排最前。
 */
class AoiMoveCoalesceLedger {
public:
    struct Entity {
        uint64_t state_seq = 0;
        int64_t pending_since_ms = 0;
        int64_t last_written_ms = 0;
        int unwritten_attempts = 0;
        bool in_flight = false;
        uint64_t in_flight_seq = 0;
        int layer = -1;  // 1 near, 0 far, -1 unknown
        float x = 0;
        float z = 0;
        float sent_x = 0;
        float sent_z = 0;
        bool has_pos = false;
        bool has_sent_pos = false;
    };

    // 仅供测试使用
    void EnableLegacyAccountingForTest(bool on) { legacy_ = on; }
    int UnwrittenAttemptsForTest(uint64_t id) const {
        auto it = entities_.find(id);
        return it == entities_.end() ? 0 : it->second.unwritten_attempts;
    }
    int64_t PendingSinceForTest(uint64_t id) const { return PendingSince(id); }
    int64_t PendingSince(uint64_t id) const {
        auto it = entities_.find(id);
        return it == entities_.end() ? 0 : it->second.pending_since_ms;
    }
    static void ResetEgressBudgetCacheForTest() { Cache().store(0, std::memory_order_relaxed); }
    void SetEnforceByteBudget(bool on) { enforce_budget_ = on; }
    void SetQuotaPercent(int pct) { quota_numerator_ = pct; }

    /**
     * 控制帧按线上口径计入本连接本秒 control 窗口，位置额度相应减少。
     * 控制帧本身不在这里被挡住（永远返回 true）。payload 为帧字节，函数内加 kOnWireHeaderBytes。
     */
    bool NoteControlWire(AoiWriteFrame frame, int payload_bytes, int64_t now) {
        if (payload_bytes < 0)
            payload_bytes = 0;
        if (budget_window_ms_ == 0 || now - budget_window_ms_ >= 1000) {
            budget_window_ms_ = now;
            budget_bytes_ = 0;
            control_bytes_ = 0;
            over_reported_ = 0;
        }
        // P0-02 Phase 2: 同连接 10ms 内连续发出的战斗/回包小帧在 Linux TCP 层会合并成同段，
        // 仅新段首帧计一次 66B 头部（单段上限 1400B MSS），消除对战斗三连推重复加收 100% 幽灵头部。
        int wire = payload_bytes + kOnWireHeaderBytes;
        if (last_ctrl_burst_ms_ > 0 && now >= last_ctrl_burst_ms_ &&
            (now - last_ctrl_burst_ms_) <= 10 &&
            ctrl_burst_payload_ + payload_bytes <= 1400) {
            wire = payload_bytes;
            ctrl_burst_payload_ += payload_bytes;
        } else {
            last_ctrl_burst_ms_ = now;
            ctrl_burst_payload_ = payload_bytes;
        }
        control_bytes_ += wire;
        // 连续令牌桶扣减控制帧开销，跨秒边界不归零，避免下一秒首帧 MOVE 抢跑超支。
        if (!tokens_initialized_) {
            pre_init_control_bytes_ += wire;
            if (token_last_ms_ == 0)
                token_last_ms_ = now;
        } else {
            RefillTokensSteady(now);
            shared_tokens_ = std::max(-static_cast<double>(token_shared_burst_),
                                      shared_tokens_ - static_cast<double>(wire));
        }
        (void)frame;
        return true;
    }
    void SetSendIntervalMs(int ms) { coalesce_interval_ms_ = ms; }
    /** 慢客户端降级时只拉长远层发送间隔。1 是不额外拉长。 */
    void SetFarIntervalScale(int scale) {
        if (scale < 1)
            scale = 1;
        if (scale > 8)
            scale = 8;
        far_interval_scale_ = scale;
    }
    // 仅对紧邻 Pick 的本批次有效。负数表示未开启强制预算。
    int PickWireLimit() const { return pick_wire_limit_; }
    int charged_total() const { return charged_total_; }
    void ClearPending() {
        for (auto &kv : entities_) {
            kv.second.pending_since_ms = 0;
            kv.second.in_flight = false;
        }
    }

    /** 这个人已经 ENTER/LEAVE。在途标记、等待时间和条目一起删掉，避免以后再被 Pick 选中。 */
    void Forget(uint64_t id) {
        if (id == 0)
            return;
        entities_.erase(id);
    }

    /** 观察者坐标刷新后重算某实体的近/远层，不重置等待起点与 state_seq。 */
    void UpdateEntityLayer(uint64_t id, int layer) {
        auto it = entities_.find(id);
        if (it != entities_.end())
            it->second.layer = layer;
    }

    void Offer(uint64_t id, uint64_t seq, int64_t now, int layer, float x = 0, float z = 0,
               bool has_pos = false) {
        if (id == 0)
            return;
        auto &ent = entities_[id];
        if (ent.state_seq != 0 && seq < ent.state_seq)
            return;
        const bool waiting = ent.pending_since_ms > 0;
        ent.state_seq = seq;
        ent.layer = layer;
        if (has_pos) {
            ent.x = x;
            ent.z = z;
            ent.has_pos = true;
        }
        if (!waiting)
            ent.pending_since_ms = now;
    }

    // 诊断水位。与决定近远配额和硬静默的配置分离，不据此增加发送名额。
    static constexpr int64_t kNearWatchMs = 500;

    std::vector<AoiMoveStamp> Pick(int64_t now, int per_conn_budget, int est_bytes, int max_n,
                                   int64_t *wait_ms) {
        if (wait_ms)
            *wait_ms = 0;
        if (max_n < 1)
            max_n = 1;
        if (est_bytes < 1)
            est_bytes = 1;
        const int64_t oldest = MaxSilenceMs(now);
        const int interval = coalesce_interval_ms_ > 0 ? coalesce_interval_ms_ : 200;
        if (last_written_flush_ms_ != 0 && now - last_written_flush_ms_ < interval) {
            if (wait_ms)
                *wait_ms = interval - (now - last_written_flush_ms_);
            return {};
        }
        bool any_hard = false;
        int limit = DecideMoveBudgetLimit(now, per_conn_budget, est_bytes, max_n, wait_ms, oldest,
                                           &any_hard);
        if (limit <= 0)
            return {};

        using Cand = aoi::MoveCandidate;
        // 当前迭代项已经带有层级与入槽时间，避免逐实体再查一次哈希表。
        std::vector<Cand> near, far;
        near.reserve(entities_.size());
        int have = 0;
        size_t waiting = 0;
        for (const auto &kv : entities_) {
            const auto &entry = kv.second;
            if (entry.in_flight || entry.pending_since_ms <= 0)
                continue;
            ++have;  // 凑批仍统计过滤远层之前的候选总数。
            Cand c;
            c.id = kv.first;
            if (legacy_) {
                c.gap = now - entry.pending_since_ms;
                near.push_back(c);
                continue;
            }
            c.gap = entry.last_written_ms <= 0 ? now + 1 : now - entry.last_written_ms;
            c.attempts = entry.unwritten_attempts;
            const int layer = entry.layer;
            c.layer = layer;
            const int64_t age = now - entry.pending_since_ms;
            c.pending_ms = age;
            c.hard = layer == 1 ? age >= NearHardSilenceMs() : age >= FarHardSilenceMs();
            if (layer == 1 && age >= kNearWatchMs)
                ++waiting;
            if (far_interval_scale_ > 1 && layer != 1 && !c.hard) {
                const int64_t need =
                    static_cast<int64_t>(AoiV2FarIntervalMs()) * far_interval_scale_;
                if (c.gap < need)
                    continue;
            }
            if (layer == 1)
                near.push_back(c);
            else
                far.push_back(c);
        }
        if (!have)
            return {};
        std::vector<Cand> chosen;
        if (legacy_) {
            chosen = aoi::PickLegacy(near, limit);
        } else {
            const int near_percent = near.empty() ? 0 : NearQuotaPercent();
            const auto priority_ms = waiting && move_experiment::NearPriority() ? kNearWatchMs : 0;
            chosen = aoi::PickByLayer(near, far, limit, near_percent, priority_ms);
            // 人已经在槽里时必须发出预算装得下的那些。凑不满默认 8 人不能再等：
            // 满员后每条连接每秒只够大约 6 人，旧条件会把这一帧退回，并每 50ms 空转一次。
            // 只在人还没到、而且预算装得下更大的一帧时，才等一个发送间隔。
            const int batch_min = MoveBatchMinEvents();
            // 预算强制时不凑批：名额本来就紧，再等 8 人会把单实体连接饿死。
            const bool batch_wait = !enforce_budget_ && !any_hard && have < batch_min &&
                                    have < limit && oldest < static_cast<int64_t>(interval);
            if (batch_wait) {
                if (wait_ms) {
                    *wait_ms = static_cast<int64_t>(interval) - oldest;
                    if (*wait_ms < 50)
                        *wait_ms = 50;
                }
                ServerStats::aoi_move_batch_hold.fetch_add(1, std::memory_order_relaxed);
                return {};
            }
        }
        if (waiting) {
            size_t picked = 0;
            for (const auto &c : chosen)
                if (c.layer == 1 && c.pending_ms >= kNearWatchMs)
                    ++picked;
            near_move::picked.fetch_add(picked, std::memory_order_relaxed);
            near_move::slot_wait.fetch_add(waiting - picked, std::memory_order_relaxed);
        }
        const int take_n = static_cast<int>(chosen.size());
        std::vector<AoiMoveStamp> out;
        out.reserve(static_cast<size_t>(take_n));
        int repicked = 0;
        uint64_t pick_age_sum = 0;
        uint64_t pick_age_n = 0;
        for (int i = 0; i < take_n; ++i) {
            const uint64_t id = chosen[static_cast<size_t>(i)].id;
            auto &ent = entities_[id];
            if (ent.pending_since_ms > 0 && now >= ent.pending_since_ms) {
                pick_age_sum += static_cast<uint64_t>(now - ent.pending_since_ms);
                ++pick_age_n;
            }
            if (ent.unwritten_attempts > 0)
                ++repicked;
            AoiMoveStamp stamp;
            stamp.entity_id = id;
            stamp.state_seq = ent.state_seq;
            out.push_back(stamp);
        }
        if (pick_age_n > 0) {
            near_move::pick_age_ms_sum.fetch_add(pick_age_sum, std::memory_order_relaxed);
            near_move::pick_age_count.fetch_add(pick_age_n, std::memory_order_relaxed);
        }
        ServerStats::aoi_move_repicked_unwritten.store(static_cast<uint64_t>(repicked),
                                                       std::memory_order_relaxed);
        ServerStats::aoi_move_repicked_samples.fetch_add(1, std::memory_order_relaxed);
        if (static_cast<int>(entities_.size()) > take_n)
            ServerStats::aoi_move_capped.fetch_add(
                static_cast<uint64_t>(entities_.size() - static_cast<size_t>(take_n)),
                std::memory_order_relaxed);
        any_hard_pick_ = any_hard;
        return out;
    }

    void NoteParked(const std::vector<AoiMoveStamp> &frame) {
        for (const auto &stamp : frame) {
            auto it = entities_.find(stamp.entity_id);
            if (it == entities_.end())
                continue;
            it->second.in_flight = !legacy_;
            it->second.in_flight_seq = stamp.state_seq;
        }
    }

    void NoteReplaced(const std::vector<AoiMoveStamp> &frame) {
        ServerStats::aoi_move_park_replaced.fetch_add(1, std::memory_order_relaxed);
        for (const auto &stamp : frame) {
            auto it = entities_.find(stamp.entity_id);
            if (it == entities_.end())
                continue;
            it->second.in_flight = false;
            if (!legacy_)
                ++it->second.unwritten_attempts;
            // 等待时间保持原值，不能因为换了一帧快照就重新计时。
        }
    }

    /** 停放帧换成更新的坐标。清掉在途标记，不记失败次数，也不重算等待时间。 */
    void NoteParkSwapped(const std::vector<AoiMoveStamp> &frame) {
        for (const auto &stamp : frame) {
            auto it = entities_.find(stamp.entity_id);
            if (it == entities_.end())
                continue;
            it->second.in_flight = false;
        }
    }

    void NoteKernelWrite(const std::vector<AoiMoveStamp> &frame, int64_t now, int frame_bytes) {
        ServerStats::aoi_move_commit.fetch_add(1, std::memory_order_relaxed);
        ServerStats::aoi_move_park_written.fetch_add(1, std::memory_order_relaxed);
        ServerStats::aoi_move_frame_events.fetch_add(frame.size(), std::memory_order_relaxed);
        ServerStats::aoi_move_frames.fetch_add(1, std::memory_order_relaxed);
        if (any_hard_pick_) {
            ServerStats::aoi_move_force_picks.fetch_add(1, std::memory_order_relaxed);
            ServerStats::aoi_move_force_bytes.fetch_add(
                static_cast<uint64_t>(frame_bytes > 0 ? frame_bytes : 0),
                std::memory_order_relaxed);
        }
        if (legacy_)
            return;
        if (frame_bytes > 0) {
            const int wire = frame_bytes + kOnWireHeaderBytes;
            budget_bytes_ += wire;
            charged_total_ += wire;
            if (tokens_initialized_) {
                RefillTokensSteady(now);
                // MOVE 消耗同时从共享桶与保底桶扣减（保底桶最低为 0），保证保底是最低份额而非叠加增量。
                shared_tokens_ = std::max(-static_cast<double>(token_shared_burst_),
                                          shared_tokens_ - static_cast<double>(wire));
                floor_tokens_ = std::max(0.0, floor_tokens_ - static_cast<double>(wire));
            }
            ServerStats::egress_admitted_bytes.fetch_add(static_cast<uint64_t>(wire),
                                                         std::memory_order_relaxed);
            ServerStats::egress_move_wire_bytes.fetch_add(static_cast<uint64_t>(wire),
                                                          std::memory_order_relaxed);
            if (window_budget_ > 0 && budget_bytes_ > window_budget_) {
                const int over = budget_bytes_ - window_budget_;
                if (over > over_reported_) {
                    ServerStats::aoi_move_budget_over_bytes.fetch_add(
                        static_cast<uint64_t>(over - over_reported_), std::memory_order_relaxed);
                    over_reported_ = over;
                }
            }
        }
        last_written_flush_ms_ = now;
        for (const auto &stamp : frame) {
            auto it = entities_.find(stamp.entity_id);
            if (it == entities_.end())
                continue;
            if (it->second.last_written_ms > 0 && now >= it->second.last_written_ms) {
                const int64_t gap = now - it->second.last_written_ms;
                AoiNoteMoveSilenceMs(gap);
                if (it->second.layer == 1) {
                    near_move::near_write_gap_ms_sum.fetch_add(static_cast<uint64_t>(gap),
                                                               std::memory_order_relaxed);
                    near_move::near_write_gap_count.fetch_add(1, std::memory_order_relaxed);
                } else if (it->second.layer == 0) {
                    near_move::far_write_gap_ms_sum.fetch_add(static_cast<uint64_t>(gap),
                                                              std::memory_order_relaxed);
                    near_move::far_write_gap_count.fetch_add(1, std::memory_order_relaxed);
                }
            }
            it->second.in_flight = false;
            it->second.last_written_ms = now;
            it->second.unwritten_attempts = 0;
            it->second.pending_since_ms = 0;
            if (it->second.has_pos) {
                it->second.sent_x = it->second.x;
                it->second.sent_z = it->second.z;
                it->second.has_sent_pos = true;
            }
            if (it->second.state_seq != stamp.state_seq)
                it->second.pending_since_ms = now;
        }
    }

    // 调用方持有槽锁。只复制诊断需要的值，离开锁后再记录日志。
    struct PendingInfo {
        uint64_t id = 0;
        uint64_t seq = 0;
        int64_t age_ms = 0;
        int layer = -1;
        int attempts = 0;
        bool in_flight = false;
    };
    PendingInfo OldestPending(int64_t now) const {
        PendingInfo result;
        for (const auto &kv : entities_) {
            const auto &e = kv.second;
            if (e.pending_since_ms <= 0 || e.pending_since_ms > now)
                continue;
            const auto age = now - e.pending_since_ms;
            if (!result.id || age > result.age_ms || (age == result.age_ms && kv.first < result.id))
                result = {kv.first, e.state_seq, age, e.layer, e.unwritten_attempts, e.in_flight};
        }
        return result;
    }

    int64_t MaxSilenceMs(int64_t now) const {
        int64_t oldest = 0;
        for (const auto &kv : entities_) {
            if (kv.second.pending_since_ms <= 0 || now < kv.second.pending_since_ms)
                continue;
            const int64_t age = now - kv.second.pending_since_ms;
            if (age > oldest)
                oldest = age;
        }
        return oldest;
    }

    void AppendSilence(int64_t now, std::vector<int64_t> *near, std::vector<int64_t> *far) const {
        for (const auto &kv : entities_) {
            if (kv.second.pending_since_ms <= 0 || now < kv.second.pending_since_ms)
                continue;
            const int64_t age = now - kv.second.pending_since_ms;
            if (kv.second.layer == 1) {
                if (near)
                    near->push_back(age);
            } else if (kv.second.layer == 0 && far) {
                far->push_back(age);
            }
        }
    }

    size_t waiting() const { return entities_.size(); }

    bool IsInFlight(uint64_t id) const {
        auto it = entities_.find(id);
        return it != entities_.end() && it->second.in_flight;
    }

    static int EgressBudgetBytesPerSec();

    /** 旧 MBPS 预算换成线上字节/秒（整机，未按实例拆）便于启动 WARN。 */
    static int LegacyBudgetBytesPerSecWholeHost();

private:
    static int ComputeBurstCap(int rate_bytes_per_sec, int min_event_wire, int burst_ms) {
        if (rate_bytes_per_sec <= 0)
            return 0;
        const int window_burst = std::max(1, rate_bytes_per_sec * burst_ms / 1000);
        const int one_event = std::min(rate_bytes_per_sec, min_event_wire);
        return std::min(rate_bytes_per_sec, std::max(window_burst, one_event));
    }

    void RefillTokensSteady(int64_t now) {
        if (!tokens_initialized_ || now <= token_last_ms_)
            return;
        const double dt_sec =
            std::min<double>(static_cast<double>(now - token_last_ms_) / 1000.0, 2.0);
        if (token_ceiling_ > 0) {
            shared_tokens_ = std::min<double>(
                static_cast<double>(token_shared_burst_),
                shared_tokens_ + static_cast<double>(token_ceiling_) * dt_sec);
        }
        if (token_floor_rate_ > 0) {
            floor_tokens_ = std::min<double>(
                static_cast<double>(token_floor_burst_),
                floor_tokens_ + static_cast<double>(token_floor_rate_) * dt_sec);
        } else {
            floor_tokens_ = 0.0;
        }
        token_last_ms_ = now;
    }

    void SyncTokenBucket(int64_t now, int ceiling, int floor_rate, int min_event_wire) {
        // 共享桶突发封顶 500ms 配额（较旧 1000ms 整窗更平滑）；保底桶允许累积至 1000ms（约 3~4 实体/帧），
        // 避免保底桶被锁死在 124B 导致永远只能发 1 实体/帧浪费 53% 头部开销。
        const int shared_burst = ComputeBurstCap(ceiling, min_event_wire, 500);
        const int floor_burst = ComputeBurstCap(floor_rate, min_event_wire, 1000);
        if (!tokens_initialized_) {
            tokens_initialized_ = true;
            token_last_ms_ = now;
            token_ceiling_ = ceiling;
            token_floor_rate_ = floor_rate;
            token_shared_burst_ = shared_burst;
            token_floor_burst_ = floor_burst;
            shared_tokens_ = std::max(-static_cast<double>(shared_burst),
                                      static_cast<double>(shared_burst) -
                                          static_cast<double>(pre_init_control_bytes_));
            floor_tokens_ = static_cast<double>(floor_burst);
            pre_init_control_bytes_ = 0;
            return;
        }
        RefillTokensSteady(now);
        // 连接数变动导致每连接配额上下调整时同步调整突发水位（稳态配额不变时差值为 0）。
        if (shared_burst > token_shared_burst_) {
            shared_tokens_ = std::min<double>(
                static_cast<double>(shared_burst),
                shared_tokens_ + static_cast<double>(shared_burst - token_shared_burst_));
        } else if (shared_burst < token_shared_burst_) {
            shared_tokens_ = std::min<double>(static_cast<double>(shared_burst), shared_tokens_);
        }
        if (floor_burst > token_floor_burst_) {
            floor_tokens_ = std::min<double>(
                static_cast<double>(floor_burst),
                floor_tokens_ + static_cast<double>(floor_burst - token_floor_burst_));
        } else if (floor_burst < token_floor_burst_) {
            floor_tokens_ = std::min<double>(static_cast<double>(floor_burst), floor_tokens_);
        }
        token_ceiling_ = ceiling;
        token_floor_rate_ = floor_rate;
        token_shared_burst_ = shared_burst;
        token_floor_burst_ = floor_burst;
    }

    int DecideMoveBudgetLimit(int64_t now, int per_conn_budget, int est_bytes, int &max_n,
                               int64_t *wait_ms, int64_t oldest, bool *any_hard_out);

    static std::atomic<int> &Cache() {
        static std::atomic<int> cache{0};
        return cache;
    }

    bool legacy_ = false;
    bool enforce_budget_ = false;
    int far_interval_scale_ = 1;
    int coalesce_interval_ms_ = 200;
    int quota_numerator_ = 100;
    int pick_wire_limit_ = -1;
    int window_budget_ = 0;
    int over_reported_ = 0;
    int charged_total_ = 0;
    bool any_hard_pick_ = false;
    std::unordered_map<uint64_t, Entity> entities_;
    int64_t last_written_flush_ms_ = 0;
    int64_t budget_window_ms_ = 0;
    int budget_bytes_ = 0;
    int control_bytes_ = 0;
    // P0-02 连续平滑令牌桶状态（共享桶 + 独立 MOVE 保底桶）
    bool tokens_initialized_ = false;
    int64_t token_last_ms_ = 0;
    int token_ceiling_ = 0;
    int token_floor_rate_ = 0;
    int token_shared_burst_ = 0;
    int token_floor_burst_ = 0;
    int pre_init_control_bytes_ = 0;
    double shared_tokens_ = 0.0;
    double floor_tokens_ = 0.0;
    int64_t last_ctrl_burst_ms_ = 0;
    int ctrl_burst_payload_ = 0;
};
