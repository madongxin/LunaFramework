/**
 * @file GameService.cpp
 * @brief 单帧 HandleFrame：反序列化、可信身份、调用 GameLogic、编码响应
 */

#include "GameService.h"

#include "ForwardMetaContext.h"
#include "GameLogic.h"
#include "Logging.h"
#include "OpsMetrics.h"
#include "ProtoFraming.h"
#include "PublicError.h"
#include "TrustedPlayerId.h"
#include "game.pb.h"

namespace gameproto {

/** 反序列化 → 可选可信 player_id → GameLogic::Handle → EncodeFrame。 */
bool HandleFrame(const std::string &request_payload, std::string *response_frame) {
    if (!response_frame)
        return false;

    game::GameRequest req;
    if (!req.ParseFromString(request_payload)) {
        LOG_ERROR << "GameService: ParseFromString failed";
        return false;
    }

    return HandleParsedFrame(req, response_frame);
}

bool HandleParsedFrame(game::GameRequest &req, std::string *response_frame) {
    if (!response_frame)
        return false;
    if (const ForwardRouteMeta *meta = ForwardMetaContext::Get()) {
        if (meta->player_id != 0) {
            const TrustedPlayerIdResult tr = ApplyTrustedPlayerId(&req, meta->player_id);
            if (tr == TrustedPlayerIdResult::Mismatch) {
                OpsMetrics::Instance().IncIdentityMismatch();
                LOG_WARN << "GameService: trusted player_id mismatch trusted=" << meta->player_id
                         << " body=" << static_cast<int>(req.body_case());
                game::GameResponse rsp;
                rsp.set_seq(req.seq());
                rsp.set_ok(false);
                rsp.set_message("player identity mismatch");
                gameproto::FillPublicError(&rsp, gameproto::kErrUnauthenticated,
                                           "player identity mismatch", req.seq(), 0);
                std::string rsp_bytes;
                if (!rsp.SerializeToString(&rsp_bytes))
                    return false;
                return EncodeFrame(rsp_bytes, response_frame);
            }
        }
    }

    game::GameResponse rsp;
    IGameLogic &logic = GameLogic::Instance();
    logic.Handle(req, &rsp);
    gameproto::PromotePublicError(&rsp, 0);

    std::string rsp_bytes;
    if (!rsp.SerializeToString(&rsp_bytes)) {
        LOG_ERROR << "GameService: SerializeToString failed";
        return false;
    }
    return EncodeFrame(rsp_bytes, response_frame);
}

}  // namespace gameproto
