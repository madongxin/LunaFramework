/**
 * @file BuffRuntime.cpp
 * @brief Buff 运行时核心实现
 */

#include "BuffRuntime.h"

#include <algorithm>
#include <cmath>

namespace combat {

bool BuffRuntime::ApplyOrRefresh(std::vector<ActiveBuff> *buffs, const BuffTableRow &tpl,
                                 uint64_t caster_id, EntityKind caster_kind, int64_t now_ms,
                                 int64_t *expire_at_out) {
    if (!buffs || tpl.buff_id == 0 || tpl.duration_ms <= 0)
        return false;
    const int64_t expire_at = now_ms + tpl.duration_ms;
    if (expire_at_out)
        *expire_at_out = expire_at;

    for (auto &b : *buffs) {
        if (b.buff_id == tpl.buff_id) {
            b.kind = tpl.kind;
            b.damage_type = tpl.damage_type;
            b.value = tpl.value;
            b.crit_chance_add = tpl.crit_chance_add;
            b.attack_pct = tpl.attack_pct;
            b.expire_at_ms = expire_at;
            b.tick_interval_ms = tpl.tick_interval_ms;
            b.caster_id = caster_id;
            b.caster_kind = caster_kind;
            if (tpl.kind == "SHIELD")
                b.shield_remaining = std::max(0.0f, tpl.value);
            if (tpl.kind == "DOT" && tpl.tick_interval_ms > 0 && b.next_tick_ms <= now_ms)
                b.next_tick_ms = now_ms + tpl.tick_interval_ms;
            return true;
        }
    }

    ActiveBuff b;
    b.buff_id = tpl.buff_id;
    b.kind = tpl.kind;
    b.damage_type = tpl.damage_type;
    b.value = tpl.value;
    b.crit_chance_add = tpl.crit_chance_add;
    b.attack_pct = tpl.attack_pct;
    b.shield_remaining = (tpl.kind == "SHIELD") ? std::max(0.0f, tpl.value) : 0.0f;
    b.expire_at_ms = expire_at;
    b.tick_interval_ms = tpl.tick_interval_ms;
    b.next_tick_ms =
        (tpl.kind == "DOT" && tpl.tick_interval_ms > 0) ? (now_ms + tpl.tick_interval_ms) : 0;
    b.caster_id = caster_id;
    b.caster_kind = caster_kind;
    buffs->push_back(std::move(b));
    return false;
}

int32_t BuffRuntime::AbsorbShield(std::vector<ActiveBuff> *buffs, int32_t incoming_damage,
                                  int32_t *absorbed_out,
                                  std::vector<uint32_t> *depleted_buff_ids,
                                  std::vector<RemovedBuff> *removed) {
    if (absorbed_out)
        *absorbed_out = 0;
    if (!buffs || incoming_damage <= 0)
        return incoming_damage;

    int32_t remain = incoming_damage;
    int32_t total_absorbed = 0;
    for (auto it = buffs->begin(); it != buffs->end() && remain > 0;) {
        if (it->kind != "SHIELD" || it->shield_remaining <= 0.0f) {
            ++it;
            continue;
        }
        const int32_t avail = static_cast<int32_t>(std::ceil(it->shield_remaining));
        const int32_t take = std::min(remain, avail);
        it->shield_remaining -= static_cast<float>(take);
        remain -= take;
        total_absorbed += take;
        if (it->shield_remaining <= 0.001f) {
            if (removed)
                removed->push_back({it->buff_id, it->caster_kind == EntityKind::Player ? it->caster_id : 0});
            if (depleted_buff_ids)
                depleted_buff_ids->push_back(it->buff_id);
            it = buffs->erase(it);
        } else {
            ++it;
        }
    }
    if (absorbed_out)
        *absorbed_out = total_absorbed;
    return remain;
}

float BuffRuntime::MoveSpeedMultiplier(const std::vector<ActiveBuff> &buffs) {
    float mult = 1.0f;
    for (const auto &b : buffs) {
        if (b.kind == "MOVE_SPEED_MOD")
            mult += b.value;
    }
    return std::max(0.2f, std::min(2.5f, mult));
}

void BuffRuntime::ApplyCombatStatBuffs(const std::vector<ActiveBuff> &buffs, CombatStats *stats) {
    if (!stats)
        return;
    float crit_bonus = 0.0f;
    float atk_pct = 0.0f;
    for (const auto &b : buffs) {
        if (b.kind != "STAT_BUFF")
            continue;
        crit_bonus += b.crit_chance_add;
        atk_pct += b.attack_pct;
    }
    if (crit_bonus != 0.0f) {
        stats->crit_chance = std::max(0.0f, std::min(1.0f, stats->crit_chance + crit_bonus));
    }
    if (atk_pct != 0.0f) {
        const float mult = std::max(0.1f, 1.0f + atk_pct);
        stats->attack = std::max(1, static_cast<int32_t>(std::lround(stats->attack * mult)));
    }
}

bool BuffRuntime::HasStun(const std::vector<ActiveBuff> &buffs) {
    for (const auto &b : buffs) {
        if (b.kind == "STUN")
            return true;
    }
    return false;
}

void BuffRuntime::Tick(std::vector<ActiveBuff> *buffs, int64_t now_ms,
                       std::vector<BuffDotTick> *dot_ticks,
                       std::vector<uint32_t> *expired_buff_ids,
                                  std::vector<RemovedBuff> *removed) {
    if (!buffs)
        return;
    for (auto it = buffs->begin(); it != buffs->end();) {
        if (it->kind == "DOT" && it->tick_interval_ms > 0 && it->next_tick_ms > 0) {
            while (it->next_tick_ms <= now_ms && it->next_tick_ms <= it->expire_at_ms) {
                if (dot_ticks && it->value > 0.0f) {
                    BuffDotTick dt;
                    dt.buff_id = it->buff_id;
                    dt.caster_id = it->caster_id;
                    dt.caster_kind = it->caster_kind;
                    dt.raw_damage = it->value;
                    dt.damage_type = it->damage_type;
                    dot_ticks->push_back(std::move(dt));
                }
                it->next_tick_ms += it->tick_interval_ms;
            }
        }
        if (now_ms >= it->expire_at_ms) {
            if (removed)
                removed->push_back({it->buff_id, it->caster_kind == EntityKind::Player ? it->caster_id : 0});
            if (expired_buff_ids)
                expired_buff_ids->push_back(it->buff_id);
            it = buffs->erase(it);
        } else {
            ++it;
        }
    }
}

}  // namespace combat
