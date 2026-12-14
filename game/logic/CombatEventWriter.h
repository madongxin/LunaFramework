#pragma once

#include "CombatTypes.h"

namespace game {
class EntitySnapshot;
class GameResponse;
}

namespace gamelogic_internal {

// 入图、全量快照和战斗增量使用相同的怪物字段。调用方负责决定收件人和可靠性。
void FillMonsterSnapshotProto(const combat::MonsterSnapshot &m, game::EntitySnapshot *out);

// 每个事件写入一条新消息，沿用原有协议字段和消息名。
void WriteCombatEvent(const combat::CombatSkillCastEvent &ev, game::GameResponse &msg);
void WriteCombatEvent(const combat::CombatDamageEvent &ev, game::GameResponse &msg);
void WriteCombatEvent(const combat::CombatBuffEvent &ev, game::GameResponse &msg);
void WriteCombatEvent(const combat::CombatTelegraphEvent &ev, game::GameResponse &msg);

}  // namespace gamelogic_internal
