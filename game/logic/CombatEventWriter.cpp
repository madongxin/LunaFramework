#include "CombatEventWriter.h"

#include "game.pb.h"

namespace gamelogic_internal {

void FillMonsterSnapshotProto(const combat::MonsterSnapshot &m, game::EntitySnapshot *out) {
    if (!out)
        return;
    out->set_player_id(m.monster_id);
    out->set_player_name(m.name);
    out->mutable_position()->set_x(m.x);
    out->mutable_position()->set_y(m.y);
    out->mutable_position()->set_z(m.z);
    out->set_yaw(m.yaw);
    out->set_hp(m.hp);
    out->set_max_hp(m.max_hp);
    out->set_state_seq(m.state_seq);
    out->set_vx(m.vx);
    out->set_vz(m.vz);
    out->set_move_start_ms(m.move_start_ms);
    out->set_entity_type(static_cast<uint32_t>(combat::EntityKind::Monster));
    out->set_template_id(m.template_id);
    out->set_life_state(m.life_state.empty() ? "ALIVE" : m.life_state);
}

void WriteCombatEvent(const combat::CombatSkillCastEvent &ev, game::GameResponse &msg) {
    msg.set_ok(true);
    msg.set_message("combat_skill_cast");
    auto *p = msg.mutable_combat_skill_cast();
    p->set_caster_id(ev.caster_id);
    p->set_caster_type(static_cast<uint32_t>(ev.caster_kind));
    p->set_skill_id(ev.skill_id);
    p->set_target_entity_id(ev.target_entity_id);
    p->set_origin_x(ev.origin_x);
    p->set_origin_z(ev.origin_z);
    p->set_target_x(ev.target_x);
    p->set_target_z(ev.target_z);
    p->set_yaw(ev.yaw);
    p->set_server_time_ms(ev.server_time_ms);
}

void WriteCombatEvent(const combat::CombatDamageEvent &ev, game::GameResponse &msg) {
    msg.set_ok(true);
    msg.set_message("combat_damage");
    auto *p = msg.mutable_combat_damage();
    p->set_attacker_id(ev.attacker_id);
    p->set_attacker_type(static_cast<uint32_t>(ev.attacker_kind));
    p->set_target_id(ev.target_id);
    p->set_target_type(static_cast<uint32_t>(ev.target_kind));
    p->set_skill_id(ev.skill_id);
    p->set_damage(ev.damage);
    p->set_is_crit(ev.is_crit);
    p->set_shield_absorbed(ev.shield_absorbed);
    p->set_target_hp(ev.target_hp);
    p->set_target_max_hp(ev.target_max_hp);
    p->set_target_killed(ev.target_killed);
    p->set_server_time_ms(ev.server_time_ms);
}

void WriteCombatEvent(const combat::CombatBuffEvent &ev, game::GameResponse &msg) {
    msg.set_ok(true);
    msg.set_message("combat_buff");
    auto *p = msg.mutable_combat_buff();
    p->set_target_id(ev.target_id);
    p->set_target_type(static_cast<uint32_t>(ev.target_kind));
    p->set_buff_id(ev.buff_id);
    p->set_active(ev.active);
    p->set_expire_at_ms(ev.expire_at_ms);
    p->set_server_time_ms(ev.server_time_ms);
}

void WriteCombatEvent(const combat::CombatTelegraphEvent &ev, game::GameResponse &msg) {
    msg.set_ok(true);
    msg.set_message("combat_telegraph");
    auto *p = msg.mutable_combat_telegraph();
    p->set_telegraph_id(ev.telegraph_id);
    p->set_caster_id(ev.caster_id);
    p->set_skill_id(ev.skill_id);
    p->set_center_x(ev.center_x);
    p->set_center_z(ev.center_z);
    p->set_radius(ev.radius);
    p->set_trigger_at_ms(ev.trigger_at_ms);
    p->set_server_time_ms(ev.server_time_ms);
}

}  // namespace gamelogic_internal
