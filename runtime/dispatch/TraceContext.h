#pragma once

/**
 * @file TraceContext.h
 * @brief 跨进程全链路 TraceID 生成、线程上下文作用域与 bRPC Attachment 透传辅助
 *
 * 约定：
 *   - 入口（Gateway 收包 / Admin HTTP / 后台任务）生成或继承 trace_id，写入线程局部 ScopedLogTrace
 *   - 跨进程 bRPC 调用优先写入 proto 的 trace_id / trace_context 字段，同时可通过
 *     EncodeTraceAttachment / DecodeTraceAttachment 透传，避免改写既有外部协议结构
 */

#include "Logging.h"

#include <cstdint>
#include <string>

namespace luna {

class TraceContext {
public:
    /** 生成进程内单调唯一的 trace_id，如 "gw-19b2c3d4-00001a"。 */
    static std::string Generate(const char *prefix = "tr");

    /** 若当前线程已有 trace_id 则直接复用，否则生成新的。 */
    static std::string CurrentOrGenerate(const char *prefix = "tr");

    /** 校验并清洗外部传入的 trace_id（仅保留 [A-Za-z0-9._:-]，最长 64 字符）。 */
    static std::string Sanitize(const std::string &raw);

    /** 编码/解码用于 bRPC request_attachment 的轻量透传头："trace_id=<id>"。 */
    static std::string EncodeAttachment(const std::string &trace_id);
    static std::string DecodeAttachment(const std::string &attachment);
};

/** 结合 TraceContext::Sanitize 与 ScopedLogTrace 的便捷 RAII 作用域。 */
class ScopedTrace {
public:
    explicit ScopedTrace(const std::string &incoming_trace_id, const char *fallback_prefix = "tr",
                         uint64_t player_id = 0)
        : trace_id_(Resolve(incoming_trace_id, fallback_prefix))
        , guard_(trace_id_.c_str(), player_id) {}

    const std::string &trace_id() const { return trace_id_; }

private:
    static std::string Resolve(const std::string &incoming, const char *prefix) {
        const std::string clean = TraceContext::Sanitize(incoming);
        return clean.empty() ? TraceContext::CurrentOrGenerate(prefix) : clean;
    }

    std::string trace_id_;
    ScopedLogTrace guard_;
};

}  // namespace luna
