#pragma once

#include "IGameDbRepository.h"
#include "PublicError.h"
#include "Status.h"

namespace luna {
namespace db {

/** 不改 ClaimMailAttachments 的返回值，只把已有 error_code 映成 Status。 */
inline luna::base::Status StatusOf(const GameDbMailClaimResult &r) {
    if (r.ok)
        return luna::base::Status::Ok();
    const std::string code = r.error_code.empty() ? gameproto::kErrInternal : r.error_code;
    return luna::base::Status::FromPublic(code, r.message, gameproto::ErrorCodeRetryable(code),
                                          "gamedb");
}

}  // namespace db
}  // namespace luna
