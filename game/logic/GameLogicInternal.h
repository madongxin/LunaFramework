#pragma once

/**
 * @file GameLogicInternal.h
 * @brief GameLogic*.cpp 共用的原文件内辅助函数。
 *
 * 仅供 game/GameLogic*.cpp 包含。公开类接口仍在 GameLogic.h。
 */

#include "GameLogic.h"
#include "PlacementStore.h"

#include <cstdint>
#include <string>

namespace gamelogic_internal {

// 入图和全量快照共用同一份存活怪物映射。
void AppendLiveMonstersToSnapshot(uint64_t map_instance_id, uint64_t map_template_id,
                                  const std::shared_ptr<const MapStaticData> &static_data,
                                  google::protobuf::RepeatedPtrField<game::EntitySnapshot> *out);

int64_t NowMs();
bool FetchAuthorityPlacement(uint64_t map_instance_id, PlacementRecord *out, std::string *err);
bool ValidateLocalAuthorityWrite(const PlacementRecord &auth, uint64_t req_epoch,
                                 uint64_t req_route_ver, std::string *err_code,
                                 bool require_complete_fence);
void FillEntitySnapshot(const MapEntity &e, game::EntitySnapshot *out);
void FillMoveSnapshot(const MapEntity &e, game::EntitySnapshot *out);
uint64_t SessionTokenPlayerId(const game::GameRequest &req);
bool CommandNeedsSessionToken(game::GameRequest::BodyCase body);

}  // namespace gamelogic_internal

using gamelogic_internal::NowMs;
using gamelogic_internal::FetchAuthorityPlacement;
using gamelogic_internal::ValidateLocalAuthorityWrite;
using gamelogic_internal::FillEntitySnapshot;
using gamelogic_internal::FillMoveSnapshot;
using gamelogic_internal::SessionTokenPlayerId;
using gamelogic_internal::CommandNeedsSessionToken;
