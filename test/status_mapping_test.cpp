#include "Status.h"

#include <cstdio>
#include <string>

int main() {
    using luna::base::Status;
    using luna::base::StatusCode;
    const Status ok = Status::Ok();
    if (!ok.ok() || ok.code != StatusCode::kOk) {
        std::printf("FAIL ok\n");
        return 1;
    }
    const Status stale = Status::FromPublic("ERR_FENCE_STALE", "fence", true, "session");
    if (stale.ok() || stale.code != StatusCode::kFailedPrecondition ||
        stale.public_code != "ERR_FENCE_STALE" || !stale.retryable ||
        std::string(stale.module) != "session") {
        std::printf("FAIL fence map\n");
        return 1;
    }
    const Status down = Status::FromPublic("ERR_DEPENDENCY_UNAVAILABLE", "down", true, "gamedb");
    if (down.code != StatusCode::kUnavailable || !down.retryable) {
        std::printf("FAIL unavailable\n");
        return 1;
    }
    const Status blank = Status::FromPublic("", "x", false, "session");
    if (blank.ok() || blank.code != StatusCode::kInternal) {
        std::printf("FAIL empty code\n");
        return 1;
    }
    const Status missing = Status::FromPublic("ERR_NOT_FOUND", "", false, "gamedb");
    if (missing.code != StatusCode::kNotFound || missing.message != "ERR_NOT_FOUND") {
        std::printf("FAIL not found message\n");
        return 1;
    }
    std::printf("OK status_mapping\n");
    return 0;
}
