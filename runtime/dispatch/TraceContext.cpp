/**
 * @file TraceContext.cpp
 * @brief 跨进程 TraceID 生成、清洗与 Attachment 编解码实现
 */

#include "TraceContext.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <unistd.h>

namespace luna {
namespace {

std::atomic<uint64_t> g_trace_seq{1};
constexpr const char kAttachPrefix[] = "trace_id=";

}  // namespace

std::string TraceContext::Generate(const char *prefix) {
    const char *p = (prefix && prefix[0]) ? prefix : "tr";
    const uint64_t seq = g_trace_seq.fetch_add(1, std::memory_order_relaxed);
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    const unsigned int pid_low = static_cast<unsigned int>(::getpid()) & 0xFFFFu;
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%.12s-%llx-%04x-%llx", p,
                  static_cast<unsigned long long>(now_ms & 0xFFFFFFFFull), pid_low,
                  static_cast<unsigned long long>(seq));
    return buf;
}

std::string TraceContext::CurrentOrGenerate(const char *prefix) {
    const char *cur = GetLogTraceId();
    if (cur && cur[0] != '\0')
        return std::string(cur);
    return Generate(prefix);
}

std::string TraceContext::Sanitize(const std::string &raw) {
    std::string out;
    out.reserve(raw.size() < 64 ? raw.size() : 64);
    for (unsigned char c : raw) {
        if (out.size() >= 64)
            break;
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == ':') {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::string TraceContext::EncodeAttachment(const std::string &trace_id) {
    const std::string clean = Sanitize(trace_id);
    if (clean.empty())
        return {};
    return std::string(kAttachPrefix) + clean;
}

std::string TraceContext::DecodeAttachment(const std::string &attachment) {
    const size_t pos = attachment.find(kAttachPrefix);
    if (pos == std::string::npos)
        return {};
    const size_t start = pos + sizeof(kAttachPrefix) - 1;
    size_t end = attachment.find_first_of(";\r\n ", start);
    if (end == std::string::npos)
        end = attachment.size();
    return Sanitize(attachment.substr(start, end - start));
}

}  // namespace luna
