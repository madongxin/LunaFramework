#pragma once

/**
 * @file GatewayEnterMapInternal.h
 * @brief 进图与场景编排各 .cpp 共用的内部辅助函数声明。
 *
 * 由 GatewayEnterMapOrchestrator.cpp（主进图）和 GatewayEnterMapScene.cpp（查分线/建副本/切线/排队/传送门）共同包含。
 */

#include "GatewayEnterMapOrchestrator.h"
#include "PlacementStore.h"
#include "game.pb.h"
#include "session.pb.h"

#include <string>

namespace gameproto {
namespace enter_internal {

/** 切线和传送门共用的入图结果。线路容量回退和传送门专属字段留在各自入口。 */
template <typename Body>
void CopyEnterRoute(const game::EnterMapRsp &em, Body *body) {
    body->set_ok(em.ok());
    body->set_message(em.message());
    body->set_error_code(em.error_code());
    body->set_map_template_id(em.map_template_id());
    body->set_map_instance_id(em.map_instance_id());
    body->set_gamelogic_instance_id(em.gamelogic_instance_id());
    body->set_owner_epoch(em.owner_epoch());
    body->set_route_version(em.route_version());
}

/** 编码进图失败响应帧并固定返回 false，方便编排流程内 `return FailEnter(...)`。 */
bool FailEnter(const game::GameRequest &req, const std::string &msg, std::string *frame,
               const std::string &error_code = {});

/** 构造失败的 EnterMap GameResponse，提升公共错误码并序列化为完整协议帧。 */
bool EncodeErr(const game::GameRequest &req, const std::string &msg, std::string *frame,
               const std::string &error_code = {});

/** 从 MapCatalog 读取目标地图的场景策略（LINE/DUNGEON 容量、分线上下限、空置回收延时）填入解析入参。 */
void ApplyEnterMapScenePolicy(const game::EnterMapReq &e, sess::ResolveOrCreateMapRequest *req,
                              ResolveOrCreateInput *in);

/** 向 SessionService（或本地 PlacementStore）解析/创建目标地图实例及权威 owner/epoch/route_version。 */
bool ResolveTarget(const game::EnterMapReq &e, uint64_t player_id, std::string *owner,
                   uint64_t *map_id, uint64_t *epoch, uint64_t *placement_rv, std::string *err,
                   std::string *err_code);

/** 中止跨 GameLogic 迁移事务（优先走 Session RPC，不可用时回落本地 SessionStore）。 */
void AbortTransfer(uint64_t player_id, const std::string &fence, const std::string &tid,
                   const std::string &from_logic);

/** 兜底校验/补齐 EnterMap 响应帧与请求 seq，防止异常路径漏回包导致客户端一直等到超时。 */
void EnsureEnterReplyFrame(const std::string &request_payload, bool ok, std::string *frame);

/** 从已编码的完整响应帧中解析外层 GameResponse.seq（供日志打印与追踪）。 */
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
