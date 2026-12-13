#pragma once

struct MapEntity;
namespace game {
class EntitySnapshot;
}

namespace gamelogic_internal {

// 只写入当前实体的协议字段。由调用方决定使用权威坐标还是呈现坐标。
void FillEntitySnapshot(const MapEntity &e, game::EntitySnapshot *out);
void FillMoveSnapshot(const MapEntity &e, game::EntitySnapshot *out);

}  // namespace gamelogic_internal
