/**
 * @file CombatWorldTick.cpp
 * @brief 按原顺序处理预警、持续效果、怪物行为与重生，锁由 Tick 统一持有。
 */

#include "CombatWorld.h"

#include "BuffRuntime.h"
#include "CombatCalculator.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace combat {


void CombatWorld::ResolveDueTelegraphsLocked(
    MapCombatState *ms, int64_t now_ms, const std::shared_ptr<const ConfigTableSnapshot> &cfg,
    std::unordered_map<uint64_t, PlayerCombatView> *players, CombatTickOutput *out) {
    if (!ms || ms->pending_telegraphs.empty() || !out)
        return;

    for (auto it = ms->pending_telegraphs.begin(); it != ms->pending_telegraphs.end();) {
        if (now_ms < it->trigger_at_ms) {
            ++it;
            continue;
        }
        const PendingTelegraph tg = *it;
        it = ms->pending_telegraphs.erase(it);

        auto cit = ms->monsters.find(tg.caster_id);
        if (cit == ms->monsters.end() || !cit->second.alive)
            continue;
        MonsterRuntimeState &caster = cit->second;
        const SkillTableRow *sk = cfg ? cfg->FindSkill(tg.skill_id) : nullptr;
        if (!sk)
            continue;

        CombatSkillCastEvent cev;
        cev.caster_id = caster.monster_id;
        cev.caster_kind = EntityKind::Monster;
        cev.skill_id = sk->skill_id;
        cev.origin_x = tg.center_x;
        cev.origin_z = tg.center_z;
        cev.target_x = tg.center_x;
        cev.target_z = tg.center_z;
        cev.yaw = caster.yaw;
        cev.server_time_ms = now_ms;
        out->casts.push_back(cev);

        if (!players)
            continue;

        const CombatStats caster_stats = MonsterCombatStats(caster);
        for (auto &pkv : *players) {
            PlayerCombatView &p = pkv.second;
            if (!p.stats.alive || p.stats.hp <= 0)
                continue;
            if (!CombatCalculator::InCircleXz(tg.center_x, tg.center_z, tg.radius, p.x, p.z))
                continue;

            DamageCalcResult dmg =
                CombatCalculator::ComputeDamage(caster_stats, p.stats, *sk, NextRand01Locked());
            if (dmg.final_damage <= 0)
                continue;

            auto &pbuffs = player_buffs_[p.player_id];
            std::vector<uint32_t> depleted;
            const int32_t hp_loss =
                BuffRuntime::AbsorbShield(&pbuffs, dmg.final_damage, &dmg.shield_absorbed,
                                          &depleted);
            for (uint32_t bid : depleted) {
                CombatBuffEvent be;
                be.target_id = p.player_id;
                be.target_kind = EntityKind::Player;
                be.buff_id = bid;
                be.active = false;
                be.expire_at_ms = now_ms;
                be.server_time_ms = now_ms;
                out->buffs.push_back(std::move(be));
            }

            p.stats.hp = std::max(0, p.stats.hp - hp_loss);
            const bool killed = (p.stats.hp == 0);
            if (killed) {
                p.stats.alive = false;
                caster.threat.erase(p.player_id);
                pbuffs.clear();
            }

            PlayerHpDelta delta;
            delta.player_id = p.player_id;
            delta.new_hp = p.stats.hp;
            delta.killed = killed;
            delta.combat_ms = now_ms;
            out->player_hp_deltas.push_back(delta);

            CombatDamageEvent dev;
            dev.attacker_id = caster.monster_id;
            dev.attacker_kind = EntityKind::Monster;
            dev.target_id = p.player_id;
            dev.target_kind = EntityKind::Player;
            dev.skill_id = sk->skill_id;
            dev.damage = hp_loss;
            dev.is_crit = dmg.is_crit;
            dev.shield_absorbed = dmg.shield_absorbed;
            dev.target_hp = p.stats.hp;
            dev.target_max_hp = p.stats.max_hp;
            dev.target_killed = killed;
            dev.server_time_ms = now_ms;
            out->damages.push_back(dev);

            if (!killed && sk->buff_id != 0) {
                if (const BuffTableRow *btpl = cfg->FindBuff(sk->buff_id)) {
                    int64_t exp = 0;
                    CombatBuffEvent be;
                    be.refreshed = BuffRuntime::ApplyOrRefresh(&pbuffs, *btpl, caster.monster_id,
                                                EntityKind::Monster, now_ms, &exp);
                    be.target_id = p.player_id;
                    be.target_kind = EntityKind::Player;
                    be.buff_id = btpl->buff_id;
                    be.active = true;
                    be.expire_at_ms = exp;
                    be.server_time_ms = now_ms;
                    out->buffs.push_back(std::move(be));
                }
            }
        }
    }
}

void CombatWorld::TickPlayerBuffsLocked(int64_t now_ms,
                                        std::unordered_map<uint64_t, PlayerCombatView> *players,
                                        CombatTickOutput *out) {
    if (!players || !out)
        return;
    for (auto &pkv : *players) {
        PlayerCombatView &p = pkv.second;
        auto bit = player_buffs_.find(p.player_id);
        if (bit == player_buffs_.end() || bit->second.empty())
            continue;
        if (!p.stats.alive || p.stats.hp <= 0) {
            bit->second.clear();
            continue;
        }
        std::vector<BuffDotTick> dots;
        std::vector<uint32_t> expired;
        BuffRuntime::Tick(&bit->second, now_ms, &dots, &expired);

        for (const auto &dt : dots) {
            if (!p.stats.alive || p.stats.hp <= 0)
                break;
            const int32_t raw_mit =
                CombatCalculator::ComputeFlatMitigatedDamage(dt.raw_damage, dt.damage_type, p.stats);
            int32_t absorbed = 0;
            std::vector<uint32_t> depleted;
            const int32_t hp_loss =
                BuffRuntime::AbsorbShield(&bit->second, raw_mit, &absorbed, &depleted);
            for (uint32_t bid : depleted) {
                CombatBuffEvent be;
                be.target_id = p.player_id;
                be.target_kind = EntityKind::Player;
                be.buff_id = bid;
                be.active = false;
                be.expire_at_ms = now_ms;
                be.server_time_ms = now_ms;
                out->buffs.push_back(std::move(be));
            }
            p.stats.hp = std::max(0, p.stats.hp - hp_loss);
            const bool killed = (p.stats.hp == 0);
            if (killed) {
                p.stats.alive = false;
                bit->second.clear();
            }

            PlayerHpDelta delta;
            delta.player_id = p.player_id;
            delta.new_hp = p.stats.hp;
            delta.killed = killed;
            delta.combat_ms = now_ms;
            out->player_hp_deltas.push_back(delta);

            CombatDamageEvent dev;
            dev.attacker_id = dt.caster_id;
            dev.attacker_kind = dt.caster_kind;
            dev.target_id = p.player_id;
            dev.target_kind = EntityKind::Player;
            dev.skill_id = dt.buff_id;
            dev.damage = hp_loss;
            dev.is_crit = false;
            dev.shield_absorbed = absorbed;
            dev.target_hp = p.stats.hp;
            dev.target_max_hp = p.stats.max_hp;
            dev.target_killed = killed;
            dev.server_time_ms = now_ms;
            out->damages.push_back(dev);
        }

        for (uint32_t bid : expired) {
            CombatBuffEvent be;
            be.target_id = p.player_id;
            be.target_kind = EntityKind::Player;
            be.buff_id = bid;
            be.active = false;
            be.expire_at_ms = now_ms;
            be.server_time_ms = now_ms;
            out->buffs.push_back(std::move(be));
        }
    }
}

void CombatWorld::Tick(int64_t now_ms, const std::shared_ptr<const ConfigTableSnapshot> &cfg,
                       std::vector<CombatTickOutput> *out_per_map) {
    static const std::unordered_map<uint64_t, std::vector<PlayerCombatView>> kEmptyPlayers;
    Tick(now_ms, kEmptyPlayers, cfg, out_per_map);
}

void CombatWorld::Tick(
    int64_t now_ms,
    const std::unordered_map<uint64_t, std::vector<PlayerCombatView>> &players_by_map,
    const std::shared_ptr<const ConfigTableSnapshot> &cfg,
    std::vector<CombatTickOutput> *out_per_map) {
    if (!out_per_map)
        return;
    std::lock_guard<std::mutex> lk(mu_);
    for (auto &mkv : maps_) {
        MapCombatState &ms = mkv.second;
        const float dt_sec =
            (ms.last_tick_ms > 0 && now_ms > ms.last_tick_ms)
                ? std::max(0.05f, std::min(0.5f, static_cast<float>(now_ms - ms.last_tick_ms) /
                                                     1000.0f))
                : 0.2f;
        ms.last_tick_ms = now_ms;

        CombatTickOutput out;
        out.map_instance_id = mkv.first;

        std::unordered_map<uint64_t, PlayerCombatView> map_players;
        auto pit = players_by_map.find(mkv.first);
        if (pit != players_by_map.end()) {
            for (const auto &pv : pit->second)
                map_players[pv.player_id] = pv;
        }

        // 1) 推进该地图玩家的周期 DOT/Buff 过期
        TickPlayerBuffsLocked(now_ms, &map_players, &out);

        // 2) 结算到点的 Boss 红圈预警范围伤害
        ResolveDueTelegraphsLocked(&ms, now_ms, cfg, &map_players, &out);

        // 3) 推进怪物 Buff、AI 状态机、尸体离场与定时重生
        MonsterAiTickContext ai_ctx;
        ai_ctx.now_ms = now_ms;
        ai_ctx.dt_sec = dt_sec;
        ai_ctx.static_data = ms.static_data.get();
        ai_ctx.cfg = cfg.get();
        ai_ctx.players = &map_players;
        ai_ctx.player_buffs = &player_buffs_;
        ai_ctx.pending_telegraphs = &ms.pending_telegraphs;
        ai_ctx.alloc_telegraph_id = [&]() { return next_telegraph_id_++; };
        ai_ctx.next_rand_01 = [&]() { return NextRand01Locked(); };
        ai_ctx.out = &out;

        for (auto &kv : ms.monsters) {
            MonsterRuntimeState &m = kv.second;
            if (m.alive) {
                if (!m.buffs.empty()) {
                    std::vector<BuffDotTick> dots;
                    std::vector<RemovedBuff> expired;
                    BuffRuntime::Tick(&m.buffs, now_ms, &dots, nullptr, &expired);

                    for (const auto &dt : dots) {
                        if (!m.alive)
                            break;
                        const int32_t raw_mit = CombatCalculator::ComputeFlatMitigatedDamage(
                            dt.raw_damage, dt.damage_type, MonsterCombatStats(m));
                        int32_t absorbed = 0;
                        std::vector<RemovedBuff> depleted;
                        const int32_t hp_loss =
                            BuffRuntime::AbsorbShield(&m.buffs, raw_mit, &absorbed, nullptr, &depleted);
                        for (const auto &removed : depleted) {
                            CombatBuffEvent be;
                            be.target_id = m.monster_id;
                            be.monster_x = m.x;
                            be.monster_z = m.z;
                            be.target_kind = EntityKind::Monster;
                            be.caster_player = removed.caster_player;
                            be.buff_id = removed.id;
                            be.active = false;
                            be.expire_at_ms = now_ms;
                            be.server_time_ms = now_ms;
                            out.buffs.push_back(std::move(be));
                        }
                        m.hp = std::max(0, m.hp - hp_loss);
                        if (dt.caster_kind == EntityKind::Player && dt.caster_id != 0)
                            m.threat[dt.caster_id] += std::max(1, hp_loss + absorbed);
                        const bool killed = (m.hp == 0);

                        CombatDamageEvent dev;
                        dev.attacker_id = dt.caster_id;
                        dev.attacker_kind = dt.caster_kind;
                        dev.target_id = m.monster_id;
                        dev.target_kind = EntityKind::Monster;
                        dev.skill_id = dt.buff_id;
                        dev.damage = hp_loss;
                        dev.is_crit = false;
                        dev.shield_absorbed = absorbed;
                        dev.target_hp = m.hp;
                        dev.target_max_hp = m.max_hp;
                        dev.target_killed = killed;
                        dev.server_time_ms = now_ms;
                        out.damages.push_back(std::move(dev));

                        if (killed) {
                            HandleMonsterKilledLocked(
                                &m, dt.caster_kind == EntityKind::Player ? dt.caster_id : 0, now_ms,
                                cfg, &out);
                        }
                    }
                    for (const auto &removed : expired) {
                        CombatBuffEvent be;
                        be.target_id = m.monster_id;
                        be.monster_x = m.x;
                        be.monster_z = m.z;
                        be.target_kind = EntityKind::Monster;
                        be.caster_player = removed.caster_player;
                        be.buff_id = removed.id;
                        be.active = false;
                        be.expire_at_ms = now_ms;
                        be.server_time_ms = now_ms;
                        out.buffs.push_back(std::move(be));
                    }
                }

                if (m.alive) {
                    MonsterAiFsm::Step(&m, ai_ctx);
                }
            } else {
                // 1) 死亡 2 秒后发 AOI LEAVE 清理尸体
                if (m.corpse_leave_at_ms > 0 && now_ms >= m.corpse_leave_at_ms) {
                    m.corpse_leave_at_ms = 0;
                    MonsterAoiEvent aev;
                    aev.op = 3;  // LEAVE
                    aev.snapshot = ToSnapshot(m);
                    aev.server_time_ms = now_ms;
                    out.monster_aoi.push_back(std::move(aev));
                }
                // 2) 野外怪物定时满血重生并发 AOI ENTER
                if (m.respawn_at_ms > 0 && now_ms >= m.respawn_at_ms) {
                    m.respawn_at_ms = 0;
                    m.corpse_leave_at_ms = 0;
                    m.alive = true;
                    m.ai_state = MonsterAiState::IdlePatrol;
                    m.target_player_id = 0;
                    m.attack_cd_until_ms = 0;
                    m.special_cd_until_ms = 0;
                    m.cast_until_ms = 0;
                    m.has_patrol_target = false;
                    m.next_patrol_ms = now_ms + 3000;
                    m.hp = m.max_hp;
                    m.x = m.spawn_x;
                    m.y = m.spawn_y;
                    m.z = m.spawn_z;
                    m.vx = 0.0f;
                    m.vz = 0.0f;
                    m.threat.clear();
                    m.buffs.clear();
                    ++m.state_seq;
                    m.last_move_ms = now_ms;

                    MonsterAoiEvent aev;
                    aev.op = 1;  // ENTER
                    aev.snapshot = ToSnapshot(m);
                    aev.server_time_ms = now_ms;
                    out.monster_aoi.push_back(std::move(aev));
                }
            }
        }

        if (!out.Empty())
            out_per_map->push_back(std::move(out));
    }
}

}  // namespace combat
