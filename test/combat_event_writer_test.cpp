#include "CombatEventWriter.h"
#include "game.pb.h"

#include <cstdio>

int main() {
    using gamelogic_internal::FillMonsterSnapshotProto;
    using gamelogic_internal::WriteCombatEvent;

    combat::MonsterSnapshot m;
    m.monster_id = 17;
    m.template_id = 42;
    m.name = "Wolf";
    m.life_state.clear();
    m.hp = 9;
    m.max_hp = 20;
    m.vx = -2;
    m.move_start_ms = 101;
    game::EntitySnapshot snap;
    FillMonsterSnapshotProto(m, nullptr);
    FillMonsterSnapshotProto(m, &snap);
    if (snap.player_id() != 17 || snap.template_id() != 42 || snap.player_name() != "Wolf" ||
        snap.life_state() != "ALIVE" || snap.hp() != 9 || snap.max_hp() != 20 ||
        snap.vx() != -2 || snap.move_start_ms() != 101 ||
        snap.entity_type() != static_cast<uint32_t>(combat::EntityKind::Monster))
        return 1;
    m.life_state = "DEAD";
    FillMonsterSnapshotProto(m, &snap);
    if (snap.life_state() != "DEAD")
        return 2;

    combat::CombatSkillCastEvent cast;
    cast.caster_id = 12;
    cast.target_entity_id = 13;
    cast.origin_x = -4;
    game::GameResponse a;
    WriteCombatEvent(cast, a);
    if (!a.ok() || a.message() != "combat_skill_cast" || a.combat_skill_cast().caster_id() != 12 ||
        a.combat_skill_cast().target_entity_id() != 13 || a.combat_skill_cast().origin_x() != -4)
        return 3;

    combat::CombatDamageEvent damage;
    damage.damage = 21;
    damage.is_crit = true;
    damage.target_killed = true;
    damage.shield_absorbed = 6;
    game::GameResponse b;
    WriteCombatEvent(damage, b);
    if (!b.ok() || b.message() != "combat_damage" || b.combat_damage().damage() != 21 ||
        !b.combat_damage().is_crit() || !b.combat_damage().target_killed() ||
        b.combat_damage().shield_absorbed() != 6)
        return 4;

    combat::CombatBuffEvent buff;
    buff.buff_id = 27;
    buff.expire_at_ms = 789;
    game::GameResponse c;
    WriteCombatEvent(buff, c);
    if (!c.ok() || c.message() != "combat_buff" || c.combat_buff().buff_id() != 27 ||
        !c.combat_buff().active() || c.combat_buff().expire_at_ms() != 789)
        return 5;

    combat::CombatTelegraphEvent telegraph;
    telegraph.radius = 3;
    telegraph.trigger_at_ms = 900;
    telegraph.server_time_ms = 800;
    game::GameResponse d;
    WriteCombatEvent(telegraph, d);
    if (!d.ok() || d.message() != "combat_telegraph" || d.combat_telegraph().radius() != 3 ||
        d.combat_telegraph().trigger_at_ms() != 900 || d.combat_telegraph().server_time_ms() != 800)
        return 6;
    std::puts("combat_event_writer_test PASS");
    return 0;
}
