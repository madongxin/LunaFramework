/**
 * @file GameLogicCombat.cpp
 * @brief 权威战斗业务接入：玩家施法结算、怪物击杀掉落入包、定时战斗 Tick 与定向广播
 */

#include "GameLogic.h"

#include "BrpcGameDbRepository.h"
#include "CombatEventWriter.h"
#include "CombatMetrics.h"
#include "CombatPushBatch.h"
#include "CombatPushQueue.h"
#include "CombatTypes.h"
#include "CombatWorld.h"
#include "ConfigTableCenter.h"
#include "FormalMode.h"
#include "GameLogicInternal.h"
#include "GameLogicPush.h"
#include "GameLogicServiceImpl.h"
#include "Logging.h"
#include "MapRuntime.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <unordered_map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

combat::CombatStats PlayerAttributesToCombatStats(const game::PlayerAttributes &p) {
    combat::CombatStats s;
    s.max_hp = p.max_hp() > 0 ? p.max_hp() : 100;
    s.hp = p.hp() > 0 ? p.hp() : (p.life_state() == "DEAD" ? 0 : s.max_hp);
    s.max_mp = p.max_mp() > 0 ? p.max_mp() : 100;
    s.mp = p.mp() >= 0 ? p.mp() : s.max_mp;
    s.attack = p.attack() > 0 ? p.attack() : 10;
    s.spell_power = p.spell_power() > 0 ? p.spell_power() : 10;
    s.defense = p.defense() >= 0 ? p.defense() : 5;
    s.magic_resistance = p.magic_resistance() >= 0 ? p.magic_resistance() : 5;
    s.crit_chance = p.crit_chance() > 0.0f ? p.crit_chance() : 0.05f;
    s.crit_damage = p.crit_damage() > 1.0f ? p.crit_damage() : 1.5f;
    s.move_speed = p.move_speed() > 0.0f ? p.move_speed() : 10.0f;
    s.attack_speed = p.attack_speed() > 0.0f ? p.attack_speed() : 1.0f;
    s.alive = (p.life_state() != "DEAD" && p.life_state() != "RESPAWNING" && s.hp > 0);
    return s;
}

bool MonsterBuffScopeEnabled() {
    static const bool enabled = [] {
        const char *v = std::getenv("LUNASERVER_MONSTER_BUFF_SCOPE");
        return v && v[0] == '1' && v[1] == 0;
    }();
    return enabled;
}

float CombatAoiRadiusM() {
    static const float r = []() {
        if (const char *env = std::getenv("LUNASERVER_COMBAT_AOI_RADIUS_M")) {
            const float v = std::strtof(env, nullptr);
            if (v >= 15.0f && v <= 500.0f)
                return v;
        }
        return 55.0f;
    }();
    return r;
}

float DistSqXz(float x1, float z1, float x2, float z2) {
    const float dx = x1 - x2;
    const float dz = z1 - z2;
    return dx * dx + dz * dz;
}

std::vector<MapRuntime::MapRecipient> FilterRecipientsByRange(
    const std::vector<MapRuntime::MapRecipient> &recipients, float x, float z,
    float radius_sq, uint64_t must_pid1 = 0, uint64_t must_pid2 = 0) {
    std::vector<MapRuntime::MapRecipient> out;
    out.reserve(recipients.size());
    for (const auto &r : recipients) {
        if ((must_pid1 != 0 && r.player_id == must_pid1) ||
            (must_pid2 != 0 && r.player_id == must_pid2) ||
            DistSqXz(r.x, r.z, x, z) <= radius_sq) {
            out.push_back(r);
        }
    }
    return out;
}

using gamelogic_internal::CombatPushBatch;

void SendCombatItems(uint64_t map_instance_id, CombatPushBatch::Items items, bool force_sync) {
    gamelogic_internal::CombatPushQueue::Instance().Submit(map_instance_id, std::move(items),
                                                           force_sync);
}

void DispatchPushToRecipients(uint64_t map_instance_id,
                              const std::vector<MapRuntime::MapRecipient> &recipients,
                              const game::GameResponse &msg, const char *message_type,
                              bool reliable, bool coalescable,
                              const GameLogic::CombatPushObserver &observer,
                              CombatPushBatch *batch = nullptr) {
    if (recipients.empty())
        return;
    std::string payload;
    if (!msg.SerializeToString(&payload)) {
        LOG_WARN << "combat push serialize failed type=" << message_type;
        return;
    }
    std::vector<GameLogicPush::GatewayPushItem> items;
    items.reserve(recipients.size());
    for (const auto &r : recipients) {
        if (observer)
            observer(r.player_id, msg);
        if (r.gateway_instance_id.empty())
            continue;
        GameLogicPush::GatewayPushItem item;
        item.gateway_instance_id = r.gateway_instance_id;
        item.player_id = r.player_id;
        item.session_id = r.session_id;
        item.message_type = message_type;
        item.payload = payload;
        item.reliable = reliable;
        item.coalescable = coalescable;
        items.push_back(std::move(item));
    }
    if (items.empty())
        return;
    if (batch)
        batch->Append(std::move(items));
    else
        SendCombatItems(map_instance_id, std::move(items), static_cast<bool>(observer));
}

void DispatchMonsterAoiByRange(
    uint64_t map_instance_id, const std::vector<MapRuntime::MapRecipient> &recipients,
    const std::vector<const combat::MonsterAoiEvent *> &evs, float radius_sq,
    bool reliable, bool coalescable, size_t max_events_per_frame,
    const GameLogic::CombatPushObserver &observer) {
    if (recipients.empty() || evs.empty())
        return;
    std::vector<GameLogicPush::GatewayPushItem> items;
    items.reserve(recipients.size());
    std::vector<std::pair<float, const combat::MonsterAoiEvent *>> nearby;
    nearby.reserve(evs.size());
    for (const auto &r : recipients) {
        nearby.clear();
        for (const auto *ev : evs) {
            const float d2 = DistSqXz(r.x, r.z, ev->snapshot.x, ev->snapshot.z);
            if (d2 <= radius_sq)
                nearby.emplace_back(d2, ev);
        }
        if (nearby.empty())
            continue;
        if (max_events_per_frame > 0 && nearby.size() > max_events_per_frame) {
            std::partial_sort(
                nearby.begin(), nearby.begin() + max_events_per_frame, nearby.end(),
                [](const auto &a, const auto &b) { return a.first < b.first; });
            nearby.resize(max_events_per_frame);
        }
        game::GameResponse msg;
        msg.set_ok(true);
        msg.set_message("aoi");
        auto *delta = msg.mutable_aoi_delta();
        delta->set_map_instance_id(map_instance_id);
        for (const auto &kv : nearby) {
            const auto *ev = kv.second;
            auto *pe = delta->add_events();
            pe->set_op(ev->op);
            gamelogic_internal::FillMonsterSnapshotProto(ev->snapshot,
                                                         pe->mutable_entity());
            pe->set_server_time_ms(ev->server_time_ms);
        }
        if (observer)
            observer(r.player_id, msg);
        if (r.gateway_instance_id.empty())
            continue;
        std::string payload;
        if (!msg.SerializeToString(&payload))
            continue;
        GameLogicPush::GatewayPushItem item;
        item.gateway_instance_id = r.gateway_instance_id;
        item.player_id = r.player_id;
        item.session_id = r.session_id;
        item.message_type = "aoi.delta.v1";
        item.payload = std::move(payload);
        item.reliable = reliable;
        item.coalescable = coalescable;
        items.push_back(std::move(item));
    }
    if (!items.empty()) {
        SendCombatItems(map_instance_id, std::move(items), static_cast<bool>(observer));
    }
}

}  // namespace

void GameLogic::SetCombatPushObserverForTest(CombatPushObserver cb) {
    std::lock_guard<std::mutex> lk(mu_);
    combat_push_observer_for_test_ = std::move(cb);
}

bool GameLogic::HandleReleaseSkill(const game::ReleaseSkillReq &req, game::GameResponse *rsp) {
    combat_metrics::Scope request_time(combat_metrics::Request);
    {
        std::string load_err;
        (void)EnsurePlayerLoaded(req.player_id(), &load_err);
    }
    const float req_tz = (req.target_z() != 0.0f) ? req.target_z() : req.target_y();
    combat_metrics::skill_requests.fetch_add(1, std::memory_order_relaxed);
    LOG_INFO << "[release_skill] recv player_id=" << req.player_id()
             << " skill_id=" << req.skill_id() << " target=(" << req.target_x() << "," << req_tz
             << ") target_ent=" << req.target_entity_id();

    MapEntity self_ent;
    uint64_t mid = 0;
    const bool on_map =
        MapRuntime::Instance().SnapshotView(req.player_id(), &self_ent, nullptr, &mid) && mid != 0;
    const auto cfg = ConfigTableCenter::Instance().Current();
    const int64_t now = NowMs();

    combat::CombatTickOutput combat_out;
    int32_t cd = (req.skill_id() == 2001) ? 3000 : 1500;
    int32_t remain_mp = 0;

    {
        std::lock_guard<std::mutex> lk(mu_);
        EnsurePlayer(req.player_id());
        auto &profile = profiles_[req.player_id()];
        if (profile.max_hp() <= 0)
            profile.set_max_hp(100);
        if (profile.max_mp() <= 0)
            profile.set_max_mp(100);
        if (profile.life_state().empty()) {
            profile.set_life_state("ALIVE");
            if (profile.hp() <= 0)
                profile.set_hp(profile.max_hp());
            if (profile.mp() <= 0)
                profile.set_mp(profile.max_mp());
        }

        if (LifeStateOf(req.player_id()) == "DEAD" ||
            LifeStateOf(req.player_id()) == "RESPAWNING" || profile.hp() <= 0) {
            rsp->set_ok(false);
            rsp->set_error_code("ERR_PLAYER_DEAD");
            rsp->set_message("ERR_PLAYER_DEAD");
            auto *body = rsp->mutable_release_skill();
            body->set_ok(false);
            body->set_error_code("ERR_PLAYER_DEAD");
            body->set_message("player is dead");
            body->set_remain_mp(profile.mp());
            combat_metrics::skill_rejected.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        // 服务端权威职业技能合法性校验：禁止跨职业释放未授权技能，禁止在线地图释放未配置技能
        const SkillTableRow *skill_cfg = cfg ? cfg->FindSkill(req.skill_id()) : nullptr;
        const uint32_t player_prof =
            profile.profession_id() != 0 ? profile.profession_id()
                                         : (profile.hero_id() == 2 ? 2u : 1u);
        if (on_map && cfg && !cfg->skills.empty() && !skill_cfg) {
            rsp->set_ok(false);
            rsp->set_error_code("ERR_UNKNOWN_SKILL");
            rsp->set_message("ERR_UNKNOWN_SKILL");
            auto *body = rsp->mutable_release_skill();
            body->set_ok(false);
            body->set_error_code("ERR_UNKNOWN_SKILL");
            body->set_message("unknown skill");
            body->set_remain_mp(profile.mp());
            combat_metrics::skill_rejected.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (skill_cfg && skill_cfg->profession_id != 0 &&
            skill_cfg->profession_id != player_prof) {
            rsp->set_ok(false);
            rsp->set_error_code("ERR_SKILL_PROFESSION_MISMATCH");
            rsp->set_message("ERR_SKILL_PROFESSION_MISMATCH");
            auto *body = rsp->mutable_release_skill();
            body->set_ok(false);
            body->set_error_code("ERR_SKILL_PROFESSION_MISMATCH");
            body->set_message("skill not allowed for profession");
            body->set_remain_mp(profile.mp());
            combat_metrics::skill_rejected.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        auto &cds = skill_cd_until_ms_[req.player_id()];
        if (cds[req.skill_id()] > now) {
            const uint32_t left = static_cast<uint32_t>(cds[req.skill_id()] - now);
            rsp->set_ok(false);
            rsp->set_error_code("ERR_SKILL_COOLDOWN");
            rsp->set_message("skill on cooldown");
            auto *body = rsp->mutable_release_skill();
            body->set_ok(false);
            body->set_error_code("ERR_SKILL_COOLDOWN");
            body->set_message("cooldown");
            body->set_cooldown_ms(left);
            body->set_remain_mp(profile.mp());
            LOG_WARN << "[release_skill] cooldown player_id=" << req.player_id()
                     << " skill_id=" << req.skill_id() << " left_ms=" << left;
            combat_metrics::skill_rejected.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        combat::CombatStats caster_stats = PlayerAttributesToCombatStats(profile);
        if (on_map) {
            combat::SkillCastInput cast_in;
            cast_in.map_instance_id = mid;
            cast_in.player_id = req.player_id();
            cast_in.skill_id = req.skill_id();
            cast_in.target_entity_id = req.target_entity_id();
            cast_in.origin_x = self_ent.x;
            cast_in.origin_z = self_ent.z;
            const bool has_combat_v2 =
                (req.cast_yaw() != 0.0f || req.target_entity_id() != 0 ||
                 req.map_instance_id() != 0 || req.target_z() != 0.0f);
            cast_in.yaw_deg = has_combat_v2 ? req.cast_yaw() : self_ent.yaw;
            cast_in.target_x = req.target_x();
            cast_in.target_z = req_tz;
            cast_in.has_explicit_target_pos = (req.target_x() != 0.0f || req_tz != 0.0f);
            cast_in.now_ms = now;

            std::string cast_err;
            bool resolved;
            {
                combat_metrics::Scope resolution(combat_metrics::Resolve);
                resolved = combat::CombatWorld::Instance().CastPlayerSkill(
                    cast_in, &caster_stats, cfg, &combat_out, &cast_err, &cd);
            }
            if (!resolved) {
                rsp->set_ok(false);
                rsp->set_error_code(cast_err.empty() ? "ERR_SKILL_FAILED" : cast_err);
                rsp->set_message(rsp->error_code());
                auto *body = rsp->mutable_release_skill();
                body->set_ok(false);
                body->set_error_code(rsp->error_code());
                body->set_message(rsp->error_code());
                body->set_remain_mp(profile.mp());
                combat_metrics::skill_rejected.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            profile.set_mp(caster_stats.mp);
            remain_mp = caster_stats.mp;
            last_combat_ms_[req.player_id()] = now;
        } else {
            // 离线/未进图单测兼容路径（如 ops_polish_test）
            if (cfg) {
                if (const SkillTableRow *sk = cfg->FindSkill(req.skill_id())) {
                    if (caster_stats.mp < sk->mp_cost) {
                        rsp->set_ok(false);
                        rsp->set_error_code("ERR_NOT_ENOUGH_MP");
                        rsp->set_message("ERR_NOT_ENOUGH_MP");
                        auto *body = rsp->mutable_release_skill();
                        body->set_ok(false);
                        body->set_error_code("ERR_NOT_ENOUGH_MP");
                        body->set_message("not enough mp");
                        body->set_remain_mp(profile.mp());
                        combat_metrics::skill_rejected.fetch_add(1, std::memory_order_relaxed);
                        return false;
                    }
                    cd = sk->cooldown_ms;
                    profile.set_mp(std::max(0, profile.mp() - sk->mp_cost));
                }
            }
            remain_mp = profile.mp();
        }
        cds[req.skill_id()] = now + cd;
    }

    if (!combat_out.Empty()) {
        combat_metrics::Scope output_time(combat_metrics::SkillOutput);
        EmitCombatOutput(combat_out);
    }

    std::ostringstream os;
    os << "skill " << req.skill_id() << " cast at (" << req.target_x() << "," << req_tz << ")";
    rsp->set_ok(true);
    rsp->set_error_code("OK");
    rsp->set_message(os.str());
    auto *body = rsp->mutable_release_skill();
    body->set_ok(true);
    body->set_error_code("OK");
    body->set_message("cast ok");
    body->set_cooldown_ms(static_cast<uint32_t>(std::max(0, cd)));
    body->set_remain_mp(remain_mp);
    combat_metrics::skill_success.fetch_add(1, std::memory_order_relaxed);
    combat_metrics::skill_damage_events.fetch_add(combat_out.damages.size(),
                                                  std::memory_order_relaxed);
    LOG_INFO << "[release_skill] ok player_id=" << req.player_id() << " skill_id=" << req.skill_id()
             << " cooldown_ms=" << cd << " remain_mp=" << remain_mp
             << " hits=" << combat_out.damages.size();
    return true;
}

void GameLogic::GrantCombatLoot(const combat::CombatLootEvent &ev) {
    if (ev.player_id == 0 || ev.items.empty())
        return;

    uint64_t final_ver = 0;
    std::vector<std::pair<uint32_t, uint32_t>> granted;
    granted.reserve(ev.items.size());

    const bool use_gamedb = BrpcGameDbRepository::Instance().started();
    for (const auto &kv : ev.items) {
        const uint32_t item_id = kv.first;
        const uint32_t count = kv.second;
        if (item_id == 0 || count == 0)
            continue;
        if (use_gamedb) {
            uint64_t expect = 0;
            {
                std::lock_guard<std::mutex> lk(mu_);
                EnsurePlayer(ev.player_id);
                expect = asset_version_[ev.player_id];
            }
            const std::string idem = "combat:loot:" + std::to_string(ev.monster_id) + ":" +
                                     std::to_string(ev.kill_seq) + ":" +
                                     std::to_string(ev.player_id) + ":" +
                                     std::to_string(item_id);
            BrpcGameDbRepository::AssetMutationResult mr;
            if (BrpcGameDbRepository::Instance().ApplyAssetMutation(
                    ev.player_id, idem, expect, "GRANT", item_id, count, "", &mr)) {
                std::lock_guard<std::mutex> lk(mu_);
                EnsurePlayer(ev.player_id);
                inventory_[ev.player_id][item_id] = mr.remain_count;
                if (mr.asset_version > asset_version_[ev.player_id])
                    asset_version_[ev.player_id] = mr.asset_version;
                final_ver = asset_version_[ev.player_id];
                granted.emplace_back(item_id, count);
            } else {
                LOG_WARN << "combat loot GameDB grant failed player=" << ev.player_id
                         << " monster=" << ev.monster_id << " item=" << item_id
                         << " err=" << mr.error_code;
            }
        } else {
            if (ApplyItemReward(ev.player_id, item_id, count)) {
                std::lock_guard<std::mutex> lk(mu_);
                final_ver = ++asset_version_[ev.player_id];
                granted.emplace_back(item_id, count);
            }
        }
    }

    if (granted.empty())
        return;

    game::GameResponse notify;
    notify.set_ok(true);
    notify.set_message("combat_loot");
    auto *loot = notify.mutable_combat_loot();
    loot->set_monster_id(ev.monster_id);
    loot->set_template_id(ev.template_id);
    loot->set_player_id(ev.player_id);
    loot->set_asset_version(static_cast<int64_t>(final_ver));
    for (const auto &g : granted) {
        auto *it = loot->add_items();
        it->set_item_id(g.first);
        it->set_count(g.second);
    }

    CombatPushObserver obs;
    {
        std::lock_guard<std::mutex> lk(mu_);
        obs = combat_push_observer_for_test_;
    }
    if (obs)
        obs(ev.player_id, notify);

    std::string gw, sid;
    GameLogicGetBoundMeta(ev.player_id, &gw, &sid, nullptr, nullptr);
    std::string payload;
    if (!gw.empty() && notify.SerializeToString(&payload)) {
        GameLogicPush::PushToBoundGateway(gw, ev.player_id, sid, "combat.loot.v1", payload, true,
                                          false, 0);
    }
}

void GameLogic::EmitCombatOutput(const combat::CombatTickOutput &out) {
    if (out.Empty())
        return;

    for (const auto &loot : out.loots) {
        GrantCombatLoot(loot);
    }

    std::vector<MapRuntime::MapRecipient> recipients;
    MapRuntime::Instance().ListMapRecipients(out.map_instance_id, &recipients);
    if (recipients.empty())
        return;

    CombatPushObserver obs;
    {
        std::lock_guard<std::mutex> lk(mu_);
        obs = combat_push_observer_for_test_;
    }

    const float combat_r = CombatAoiRadiusM();
    const float combat_r2 = combat_r * combat_r;
    const float lifecycle_r = std::max(combat_r, 80.0f);
    const float lifecycle_r2 = lifecycle_r * lifecycle_r;

    std::unordered_map<uint64_t, std::pair<float, float>> player_pos;
    if (!out.damages.empty() || !out.buffs.empty()) {
        player_pos.reserve(recipients.size());
        for (const auto &r : recipients)
            player_pos.emplace(r.player_id, std::make_pair(r.x, r.z));
    }

    static const bool combine = [] {
        const char *v = std::getenv("LUNASERVER_COMBAT_BATCH_PUSH");
        return v && std::string(v) == "1";
    }();
    const uint64_t map_id = out.map_instance_id;
    const bool force_sync = static_cast<bool>(obs);
    CombatPushBatch batch(combine, [map_id, force_sync](CombatPushBatch::Items items) {
        SendCombatItems(map_id, std::move(items), force_sync);
    });
    for (const auto &ev : out.casts) {
        std::vector<MapRuntime::MapRecipient> scoped;
        if (ev.caster_kind == combat::EntityKind::Player) {
            // 玩家施法只推给自身与当前 AOI 真正能看见该施法者的观察者，彻底避免“只见特效不见人”并节省出口带宽
            MapRuntime::Instance().ListEntityWatchers(out.map_instance_id, ev.caster_id, &scoped,
                                                      true);
        } else {
            const uint64_t p2 = ev.target_entity_id;
            scoped = FilterRecipientsByRange(recipients, ev.origin_x, ev.origin_z, combat_r2, 0,
                                             p2);
        }
        if (scoped.empty())
            continue;
        game::GameResponse msg;
        gamelogic_internal::WriteCombatEvent(ev, msg);
        combat_metrics::cast_recipients.fetch_add(scoped.size(), std::memory_order_relaxed);
        DispatchPushToRecipients(map_id, scoped, msg, "combat.skill_cast.v1", false, false, obs,
                                 &batch);
    }

    for (const auto &ev : out.damages) {
        // 即使击杀事件最后没有收件人，也不能跨可靠边界聚合。
        if (ev.target_killed)
            batch.Flush();
        const uint64_t p1 = ev.attacker_kind == combat::EntityKind::Player ? ev.attacker_id : 0;
        const uint64_t p2 = ev.target_kind == combat::EntityKind::Player ? ev.target_id : 0;
        const std::vector<MapRuntime::MapRecipient> *target_rec = &recipients;
        std::vector<MapRuntime::MapRecipient> scoped;
        auto it = (p2 != 0) ? player_pos.find(p2) : player_pos.find(p1);
        if (it == player_pos.end() && p1 != 0)
            it = player_pos.find(p1);
        if (it != player_pos.end()) {
            scoped = FilterRecipientsByRange(recipients, it->second.first, it->second.second,
                                             combat_r2, p1, p2);
            target_rec = &scoped;
        }
        if (target_rec->empty())
            continue;
        game::GameResponse msg;
        gamelogic_internal::WriteCombatEvent(ev, msg);
        combat_metrics::damage_recipients.fetch_add(target_rec->size(), std::memory_order_relaxed);
        DispatchPushToRecipients(map_id, *target_rec, msg, "combat.damage.v1", ev.target_killed,
                                 false, obs, ev.target_killed ? nullptr : &batch);
    }

    for (const auto &ev : out.buffs) {
        const uint64_t p1 = ev.target_kind == combat::EntityKind::Player ? ev.target_id : 0;
        const std::vector<MapRuntime::MapRecipient> *target_rec = &recipients;
        std::vector<MapRuntime::MapRecipient> scoped;
        auto it = (p1 != 0) ? player_pos.find(p1) : player_pos.end();
        // 怪物不在玩家坐标表中。使用事件快照，空集合也不能回退到全图。
        if (ev.target_kind == combat::EntityKind::Monster && MonsterBuffScopeEnabled()) {
            for (const auto &r : recipients) {
                if (ev.VisibleTo(r.player_id, r.x, r.z, combat_r2))
                    scoped.push_back(r);
            }
            target_rec = &scoped;
        } else if (it != player_pos.end()) {
            scoped = FilterRecipientsByRange(recipients, it->second.first, it->second.second,
                                             combat_r2, p1, 0);
            target_rec = &scoped;
        }
        combat_metrics::NoteBuff(ev.target_kind == combat::EntityKind::Monster, ev.active,
                                 ev.refreshed, target_rec->size());
        if (target_rec->empty())
            continue;
        game::GameResponse msg;
        gamelogic_internal::WriteCombatEvent(ev, msg);
        DispatchPushToRecipients(map_id, *target_rec, msg, "combat.buff.v1", false, false, obs,
                                 &batch);
    }

    batch.Flush();
    for (const auto &ev : out.telegraphs) {
        auto scoped = FilterRecipientsByRange(recipients, ev.center_x, ev.center_z,
                                              combat_r2);
        if (scoped.empty())
            continue;
        game::GameResponse msg;
        gamelogic_internal::WriteCombatEvent(ev, msg);
        DispatchPushToRecipients(map_id, scoped, msg, "combat.telegraph.v1", true, false, obs);
    }

    if (!out.monster_aoi.empty()) {
        std::vector<const combat::MonsterAoiEvent *> reliable_evs;
        std::vector<const combat::MonsterAoiEvent *> move_evs;
        reliable_evs.reserve(out.monster_aoi.size());
        move_evs.reserve(out.monster_aoi.size());
        for (const auto &ev : out.monster_aoi) {
            if (ev.op == 1 || ev.op == 3)
                reliable_evs.push_back(&ev);
            else
                move_evs.push_back(&ev);
        }
        // 1) 怪物重生(ENTER)/清尸(LEAVE) 单独走可靠急送，且按 80m 空间裁剪，严禁连坐移动帧
        DispatchMonsterAoiByRange(out.map_instance_id, recipients, reliable_evs,
                                  lifecycle_r2, /*reliable=*/true, /*coalescable=*/false,
                                  /*max_events_per_frame=*/0, obs);
        // 2) 怪物 MOVE 按 55m 空间裁剪、单帧上限 16 只，并标记 coalescable=true 接入网关合帧与预算
        DispatchMonsterAoiByRange(out.map_instance_id, recipients, move_evs,
                                  combat_r2, /*reliable=*/false, /*coalescable=*/true,
                                  /*max_events_per_frame=*/16, obs);
    }
}

void GameLogic::TickPlayerRegen(int64_t now_ms) {
    constexpr int64_t kRegenIntervalMs = 1000;
    constexpr int64_t kOutOfCombatDelayMs = 5000;
    std::lock_guard<std::mutex> lk(mu_);
    if (last_regen_tick_ms_ != 0 && (now_ms - last_regen_tick_ms_) < kRegenIntervalMs)
        return;
    last_regen_tick_ms_ = now_ms;
    for (auto &kv : profiles_) {
        auto &p = kv.second;
        if (p.life_state() == "DEAD" || p.life_state() == "RESPAWNING")
            continue;
        const int32_t max_hp = p.max_hp() > 0 ? p.max_hp() : 100;
        const int32_t max_mp = p.max_mp() > 0 ? p.max_mp() : 100;
        if (p.mp() < max_mp)
            p.set_mp(std::min(max_mp, p.mp() + 3));
        const auto cit = last_combat_ms_.find(kv.first);
        const bool out_of_combat =
            (cit == last_combat_ms_.end() || (now_ms - cit->second) >= kOutOfCombatDelayMs);
        if (out_of_combat && p.hp() > 0 && p.hp() < max_hp) {
            const int32_t heal = std::max(1, max_hp / 20);
            p.set_hp(std::min(max_hp, p.hp() + heal));
        }
    }
}

void GameLogic::TickCombat() {
    const int64_t now_ms = NowMs();
    TickPlayerRegen(now_ms);
    const auto cfg = ConfigTableCenter::Instance().Current();

    // 采集各地图在线玩家的位置与战斗属性（先查 MapRuntime，再读 GameLogic::profiles_，绝不嵌套持锁）
    std::unordered_map<uint64_t, std::vector<combat::PlayerCombatView>> players_by_map;
    const std::vector<uint64_t> all_players = MapRuntime::Instance().ListPlayers();
    struct RawPlayerPos {
        uint64_t player_id = 0;
        uint64_t map_instance_id = 0;
        float x = 0.0f;
        float z = 0.0f;
    };
    std::vector<RawPlayerPos> positioned;
    positioned.reserve(all_players.size());
    for (uint64_t pid : all_players) {
        MapEntity ent;
        uint64_t mid = 0;
        if (MapRuntime::Instance().SnapshotView(pid, &ent, nullptr, &mid) && mid != 0 &&
            ent.connected) {
            positioned.push_back(RawPlayerPos{pid, mid, ent.x, ent.z});
        }
    }
    if (!positioned.empty()) {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto &rp : positioned) {
            EnsurePlayer(rp.player_id);
            auto &p = profiles_[rp.player_id];
            if (p.max_hp() <= 0)
                p.set_max_hp(100);
            if (p.max_mp() <= 0)
                p.set_max_mp(100);
            if (p.life_state().empty()) {
                p.set_life_state("ALIVE");
                if (p.hp() <= 0)
                    p.set_hp(p.max_hp());
                if (p.mp() <= 0)
                    p.set_mp(p.max_mp());
            }
            combat::PlayerCombatView pv;
            pv.player_id = rp.player_id;
            pv.x = rp.x;
            pv.z = rp.z;
            pv.stats = PlayerAttributesToCombatStats(p);
            players_by_map[rp.map_instance_id].push_back(pv);
        }
    }

    std::vector<combat::CombatTickOutput> outputs;
    const auto tick_start = std::chrono::steady_clock::now();
    combat::CombatWorld::Instance().Tick(now_ms, players_by_map, cfg, &outputs);
    const auto tick_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - tick_start).count();
    combat_metrics::ticks.fetch_add(1, std::memory_order_relaxed);
    combat_metrics::tick_microseconds.fetch_add(tick_us, std::memory_order_relaxed);

    // 将权威玩家血量变更与死亡态回写到 GameLogic::profiles_
    bool any_delta = false;
    for (const auto &out : outputs) {
        if (!out.player_hp_deltas.empty()) {
            any_delta = true;
            break;
        }
    }
    if (any_delta) {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto &out : outputs) {
            for (const auto &d : out.player_hp_deltas) {
                EnsurePlayer(d.player_id);
                auto &p = profiles_[d.player_id];
                p.set_hp(std::max(0, d.new_hp));
                if (d.killed || d.new_hp <= 0) {
                    p.set_hp(0);
                    p.set_life_state("DEAD");
                    if (dead_since_ms_.find(d.player_id) == dead_since_ms_.end())
                        dead_since_ms_[d.player_id] = now_ms;
                }
                last_combat_ms_[d.player_id] = d.combat_ms;
            }
        }
    }

    for (const auto &out : outputs) {
        combat_metrics::Scope output_time(combat_metrics::TickOutput);
        EmitCombatOutput(out);
    }

    TickAutoRespawn(now_ms);
}

void GameLogic::TickAutoRespawn(int64_t now_ms) {
    int64_t delay_ms = 3000;
    if (const char *env = std::getenv("LUNASERVER_AUTO_RESPAWN_MS")) {
        const int64_t parsed = std::strtoll(env, nullptr, 10);
        if (parsed <= 0)
            return;
        delay_ms = parsed;
    }

    std::vector<uint64_t> due;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = dead_since_ms_.begin(); it != dead_since_ms_.end();) {
            auto pit = profiles_.find(it->first);
            if (pit == profiles_.end() || pit->second.life_state() != "DEAD") {
                it = dead_since_ms_.erase(it);
                continue;
            }
            if (now_ms - it->second >= delay_ms) {
                due.push_back(it->first);
                it = dead_since_ms_.erase(it);
                continue;
            }
            ++it;
        }
    }

    if (due.empty())
        return;

    CombatPushObserver obs;
    {
        std::lock_guard<std::mutex> lk(mu_);
        obs = combat_push_observer_for_test_;
    }

    for (uint64_t pid : due) {
        const uint64_t mid = MapRuntime::Instance().PlayerMap(pid);
        if (mid == 0)
            continue;
        game::RespawnReq req;
        req.set_player_id(pid);
        req.set_map_instance_id(mid);
        req.set_operation_id("auto_respawn_" + std::to_string(pid) + "_" + std::to_string(now_ms));
        game::GameResponse rsp;
        if (!HandleRespawn(req, &rsp) || !rsp.ok())
            continue;

        // 主动向该玩家推送全量状态快照，确保客户端/压测机器人无需手动点击即可恢复 ALIVE 满血满蓝
        game::WorldSnapshotReq snap_req;
        snap_req.set_player_id(pid);
        game::GameResponse snap_rsp;
        if (HandleWorldSnapshot(snap_req, &snap_rsp) && snap_rsp.ok() && snap_rsp.has_full_snapshot()) {
            std::vector<MapRuntime::MapRecipient> all_rec;
            MapRuntime::Instance().ListMapRecipients(mid, &all_rec);
            std::vector<MapRuntime::MapRecipient> target;
            for (const auto &r : all_rec) {
                if (r.player_id == pid) {
                    target.push_back(r);
                    break;
                }
            }
            if (!target.empty()) {
                DispatchPushToRecipients(mid, target, snap_rsp, "world.snapshot.v1", true, false, obs);
            }
        }
    }
}
