#pragma once

#include "ProtoFraming.h"
#include "PublicError.h"
#include "game.pb.h"

#include <cstdint>
#include <string>

namespace gameproto {

/**
 * @brief 统一提升公共错误码并将 GameResponse 序列化为带长度前缀的 TCP 协议帧。
 *
 * PromotePublicError 会补齐外层 error_code/ok 语义并统计错误码指标，确保客户端收到一致的错误格式。
 */
inline bool EncodeGatewayAuthResponse(game::GameResponse &rsp, std::string *frame,
                                      uint64_t conn_id = 0) {
    gameproto::PromotePublicError(&rsp, conn_id);
    std::string body;
    if (!rsp.SerializeToString(&body))
        return false;
    return EncodeFrame(body, frame);
}

}  // namespace gameproto
