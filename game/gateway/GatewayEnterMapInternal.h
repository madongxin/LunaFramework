#pragma once

/**
 * @file GatewayEnterMapInternal.h
 * @brief 进图编排各 .cpp 共用的辅助函数。
 *
 * 本目录的 GatewayEnterMapOrchestrator.cpp 和 GatewayEnterMapScene.cpp 一起用。
 */

#include "GatewayEnterMapOrchestrator.h"
#include "PlacementStore.h"
#include "game.pb.h"
#include "session.pb.h"

#include <string>

namespace gameproto {
namespace enter_internal {

bool FailEnter(const game::GameRequest &req, const std::string &msg, std::string *frame,
               const std::string &error_code = {});
bool EncodeErr(const game::GameRequest &req, const std::string &msg, std::string *frame,
               const std::string &error_code = {});
void ApplyEnterMapScenePolicy(const game::EnterMapReq &e, sess::ResolveOrCreateMapRequest *req,
                              ResolveOrCreateInput *in);
bool ResolveTarget(const game::EnterMapReq &e, uint64_t player_id, std::string *owner,
                   uint64_t *map_id, uint64_t *epoch, uint64_t *placement_rv, std::string *err,
                   std::string *err_code);
void AbortTransfer(uint64_t player_id, const std::string &fence, const std::string &tid,
                   const std::string &from_logic);
void EnsureEnterReplyFrame(const std::string &request_payload, bool ok, std::string *frame);
uint64_t FrameSeq(const std::string &frame);

}  // namespace enter_internal

using enter_internal::AbortTransfer;
using enter_internal::ApplyEnterMapScenePolicy;
using enter_internal::EncodeErr;
using enter_internal::EnsureEnterReplyFrame;
using enter_internal::FailEnter;
using enter_internal::FrameSeq;
using enter_internal::ResolveTarget;

}  // namespace gameproto
