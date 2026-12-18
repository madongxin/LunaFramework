#pragma once

#include <atomic>
#include <chrono>
#include <ostream>
#include <cstdint>

// 每个进程独立累计，不附带玩家 ID 或地图 ID。只用于观测，不参与同步和玩法判定。
namespace combat_metrics {
inline std::atomic<uint64_t> skill_requests{0};
inline std::atomic<uint64_t> skill_success{0};
inline std::atomic<uint64_t> skill_rejected{0};
inline std::atomic<uint64_t> skill_damage_events{0};
inline std::atomic<uint64_t> cast_recipients{0};
inline std::atomic<uint64_t> damage_recipients{0};
inline std::atomic<uint64_t> ticks{0};
inline std::atomic<uint64_t> tick_microseconds{0};
// P1-02 战斗输出异步队列指标：入队/发出/满队丢弃（仅非可靠）/当前深度/队列等待耗时
inline std::atomic<uint64_t> push_queue_enqueued{0};
inline std::atomic<uint64_t> push_queue_sent{0};
inline std::atomic<uint64_t> push_queue_dropped{0};
inline std::atomic<int64_t> push_queue_depth{0};
inline std::atomic<uint64_t> push_queue_wait_us{0};
// 按目标与动作分组，分母是事件数，分子是选中的收件人数，不代表网关已写出。
struct BuffStats {
    std::atomic<uint64_t> events{0};
    std::atomic<uint64_t> recipients{0};
};
inline BuffStats buff[2][3]{};
inline void NoteBuff(bool monster, bool active, bool refreshed, uint64_t recipients) {
    auto &row = buff[monster][active ? (refreshed ? 1 : 0) : 2];
    row.events.fetch_add(1, std::memory_order_relaxed);
    row.recipients.fetch_add(recipients, std::memory_order_relaxed);
}
inline void ExportBuff(std::ostream &os) {
    constexpr const char *actions[] = {"apply", "refresh", "remove"};
    for (bool fanout : {false, true}) {
        const char *key = fanout ? "lunaserver_combat_buff_recipients_total"
                                 : "lunaserver_combat_buff_events_total";
        os << "# HELP " << key << (fanout ? " Selected recipients." : " Buff events on occupied maps.")
           << "\n# TYPE " << key << " counter\n";
        for (int m = 0; m < 2; ++m) {
            for (int i = 0; i < 3; ++i) {
                const auto &row = buff[m][i];
                os << key << "{target=\"" << (m ? "monster" : "player")
                   << "\",action=\"" << actions[i] << "\"} "
                   << (fanout ? row.recipients : row.events).load(std::memory_order_relaxed) << '\n';
            }
        }
    }
}
// 以下阶段有嵌套关系。按各自样本数估算均值，不相加，不用玩家 ID 作标签。
enum Stage { Request, Resolve, SkillOutput, TickOutput, GroupedPush, StageCount };
inline constexpr const char *stages[] = {"request", "resolve", "skill_output", "tick_output", "grouped_push"};
static_assert(sizeof(stages) / sizeof(*stages) == StageCount);
struct Duration {
    std::atomic<uint64_t> count{0}, us{0}, slow{0};
    void Add(uint64_t value) {
        count.fetch_add(1, std::memory_order_relaxed);
        us.fetch_add(value, std::memory_order_relaxed);
        if (value > 20000)
            slow.fetch_add(1, std::memory_order_relaxed);
    }
};
inline Duration times[StageCount]{};
class Scope {
    using Clock = std::chrono::steady_clock;
    Stage stage_;
    Clock::time_point start_;
public:
    explicit Scope(Stage stage) : stage_(stage), start_(Clock::now()) {}
    Scope(const Scope &) = delete;
    Scope &operator=(const Scope &) = delete;
    ~Scope() {
        times[stage_].Add(std::chrono::duration_cast<std::chrono::microseconds>(
            Clock::now() - start_).count());
    }
};

inline void ExportTiming(std::ostream &os) {
    auto emit = [&](const char *key, const char *help, auto member) {
        os << "# HELP " << key << " " << help << "\n# TYPE " << key << " counter\n";
        for (int i = 0; i < StageCount; ++i)
            os << key << "{stage=\"" << stages[i] << "\"} "
               << (times[i].*member).load(std::memory_order_relaxed) << '\n';
    };
    emit("lunaserver_combat_stage_samples_total", "Completed stage samples.", &Duration::count);
    emit("lunaserver_combat_stage_us_total", "Elapsed microseconds including nested stages.", &Duration::us);
    emit("lunaserver_combat_stage_over_20ms_total", "Samples over 20 milliseconds.", &Duration::slow);
    os << "# HELP lunaserver_combat_push_queue_enqueued_total Combat output batches enqueued to ordered async queue.\n"
          "# TYPE lunaserver_combat_push_queue_enqueued_total counter\n"
       << "lunaserver_combat_push_queue_enqueued_total "
       << push_queue_enqueued.load(std::memory_order_relaxed) << "\n"
       << "# HELP lunaserver_combat_push_queue_sent_total Combat output batches sent by ordered async queue.\n"
          "# TYPE lunaserver_combat_push_queue_sent_total counter\n"
       << "lunaserver_combat_push_queue_sent_total "
       << push_queue_sent.load(std::memory_order_relaxed) << "\n"
       << "# HELP lunaserver_combat_push_queue_dropped_total Unreliable combat batches dropped when async queue was full.\n"
          "# TYPE lunaserver_combat_push_queue_dropped_total counter\n"
       << "lunaserver_combat_push_queue_dropped_total "
       << push_queue_dropped.load(std::memory_order_relaxed) << "\n"
       << "# HELP lunaserver_combat_push_queue_depth Current queued batches in ordered combat output queue.\n"
          "# TYPE lunaserver_combat_push_queue_depth gauge\n"
       << "lunaserver_combat_push_queue_depth "
       << push_queue_depth.load(std::memory_order_relaxed) << "\n"
       << "# HELP lunaserver_combat_push_queue_wait_us_total Total queue wait microseconds before combat push RPC.\n"
          "# TYPE lunaserver_combat_push_queue_wait_us_total counter\n"
       << "lunaserver_combat_push_queue_wait_us_total "
       << push_queue_wait_us.load(std::memory_order_relaxed) << "\n";
}
}  // namespace combat_metrics
