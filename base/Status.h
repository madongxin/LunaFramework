#pragma once

/**
 * 进程内部的结果类型。对外 ERR_* 字符串仍以 PublicError 为准，这里只做映射。
 */

#include <string>
#include <utility>

namespace luna {
namespace base {

enum class StatusCode {
    kOk = 0,
    kInvalidArgument,
    kNotFound,
    kFailedPrecondition,
    kUnavailable,
    kInternal,
};

struct Status {
    StatusCode code = StatusCode::kOk;
    std::string public_code;
    std::string message;
    bool retryable = false;
    const char *module = "";

    bool ok() const { return code == StatusCode::kOk; }

    static Status Ok() { return Status(); }

    static Status FromPublic(const std::string &public_code, const std::string &message,
                             bool retryable, const char *module) {
        Status s;
        s.public_code = public_code;
        s.message = message.empty() ? public_code : message;
        s.retryable = retryable;
        s.module = module ? module : "";
        s.code = public_code.empty() ? StatusCode::kInternal : CodeFor(public_code);
        return s;
    }

    static StatusCode CodeFor(const std::string &public_code) {
        if (public_code.empty() || public_code == "OK")
            return StatusCode::kOk;
        if (public_code == "ERR_INVALID_ARGUMENT" || public_code == "ERR_STALE_SEQ" ||
            public_code == "ERR_MOVE_TOO_FAST")
            return StatusCode::kInvalidArgument;
        if (public_code == "ERR_NOT_FOUND" || public_code == "ERR_ACCOUNT_NOT_FOUND" ||
            public_code == "ERR_NOT_ON_MAP")
            return StatusCode::kNotFound;
        if (public_code == "ERR_DEPENDENCY_UNAVAILABLE" || public_code == "ERR_OVERLOADED")
            return StatusCode::kUnavailable;
        if (public_code == "ERR_FENCE_STALE" || public_code == "ERR_SESSION_EXPIRED" ||
            public_code == "ERR_AOI_RESYNC_REQUIRED")
            return StatusCode::kFailedPrecondition;
        return StatusCode::kInternal;
    }
};

template <typename T>
struct Result {
    Status status;
    T value{};

    bool ok() const { return status.ok(); }

    static Result Ok(T v) {
        Result r;
        r.value = std::move(v);
        return r;
    }

    static Result Fail(Status s) {
        Result r;
        r.status = std::move(s);
        return r;
    }
};

}  // namespace base
}  // namespace luna
