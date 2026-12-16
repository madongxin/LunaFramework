#pragma once

#include "game.pb.h"
#include <atomic>
#include <cstdint>
#include <ostream>

// 只细分原 reply 口径。标签来自固定枚举，禁止把任意 message_type 或玩家 ID 写进指标。
namespace reply_traffic {
enum Kind { Other, Skill, Cast, Damage, Buff, Telegraph, Loot, Ack, Social, Mail, Session, Push, Count };
inline constexpr const char *names[] = {"other", "release_skill", "cast", "damage", "buff",
                                        "telegraph", "loot", "ack", "social", "mail", "session", "push"};
static_assert(sizeof(names) / sizeof(*names) == Count);

// 只接纳普通施法、Buff 与非击杀伤害。可靠封装、控制帧和未知类型均立即发送。
inline bool CanBatch(const game::GameResponse &g) {
    return g.seq() == 0 && !g.has_server_push() &&
           (g.has_combat_skill_cast() || g.has_combat_buff() ||
            (g.has_combat_damage() && !g.combat_damage().target_killed()));
}

inline Kind Classify(const game::GameResponse &g) {
    if (g.has_server_push()) {
        const auto &type = g.server_push().message_type();
        if (type == "combat.skill_cast.v1") return Cast;
        if (type == "combat.damage.v1") return Damage;
        if (type == "combat.buff.v1") return Buff;
        if (type == "combat.telegraph.v1") return Telegraph;
        if (type == "combat.loot.v1") return Loot;
        return Push;
    }
    if (g.has_release_skill()) return Skill;
    if (g.has_combat_skill_cast()) return Cast;
    if (g.has_combat_damage()) return Damage;
    if (g.has_combat_buff()) return Buff;
    if (g.has_combat_telegraph()) return Telegraph;
    if (g.has_combat_loot()) return Loot;
    if (g.has_push_ack()) return Ack;
    if (g.has_login() || g.has_logout() || g.body_case() == 25 || g.has_reconnect()) return Session;
    const int field = g.body_case();
    if ((field >= 30 && field <= 39) || field == 63 || field == 64) return Mail;
    if (field == 50 || field == 51 || field == 73 || (field >= 82 && field <= 94)) return Social;
    return Other;
}

inline std::atomic<uint64_t> frames[Count]{}, bytes[Count]{}, failures[Count]{};
inline void Note(Kind k, uint64_t size, bool ok) {
    if (!ok) {
        failures[k].fetch_add(1, std::memory_order_relaxed);
        return;
    }
    frames[k].fetch_add(1, std::memory_order_relaxed);
    bytes[k].fetch_add(size, std::memory_order_relaxed);
}

inline void Reset() {
    for (int i = 0; i < Count; ++i)
        frames[i] = bytes[i] = failures[i] = 0;
}

inline void Export(std::ostream &os) {
    auto write = [&](const char *name, const char *help, const std::atomic<uint64_t> *values) {
        os << "# HELP " << name << " " << help << "\n# TYPE " << name << " counter\n";
        for (int i = 0; i < Count; ++i)
            os << name << "{kind=\"" << names[i] << "\"} "
               << values[i].load(std::memory_order_relaxed) << "\n";
    };
    write("lunaserver_reply_frames_total", "Accepted reply frames by business kind.", frames);
    write("lunaserver_reply_bytes_total", "Accepted framed bytes excluding transport headers.", bytes);
    write("lunaserver_reply_failures_total", "Failed reply write attempts, not final losses.", failures);
}
}  // namespace reply_traffic
