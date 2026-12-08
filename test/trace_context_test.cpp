/**
 * @file trace_context_test.cpp
 * @brief 跨进程 TraceID 生成、清洗、Attachment 编解码与日志自动注入单元测试
 */

#include "Logging.h"
#include "TraceContext.h"

#include <cassert>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

std::mutex g_cap_mu;
std::string g_captured;

void CaptureOutput(const char *data, int len) {
    std::lock_guard<std::mutex> lk(g_cap_mu);
    g_captured.append(data, static_cast<size_t>(len));
}

void TestGenerateAndSanitize() {
    const std::string a = luna::TraceContext::Generate("gw");
    const std::string b = luna::TraceContext::Generate("gw");
    assert(!a.empty() && !b.empty());
    assert(a != b);
    assert(a.rfind("gw-", 0) == 0);

    assert(luna::TraceContext::Sanitize("gw-123_abc:4.5\r\n\"bad") == "gw-123_abc:4.5bad");
    const std::string encoded = luna::TraceContext::EncodeAttachment("gw-99-1");
    assert(encoded == "trace_id=gw-99-1");
    assert(luna::TraceContext::DecodeAttachment(encoded) == "gw-99-1");
    assert(luna::TraceContext::DecodeAttachment("k=v;trace_id=abc_123;x=1") == "abc_123");
    assert(luna::TraceContext::DecodeAttachment("no_trace_here").empty());
    std::cout << "PASS: generate/sanitize/attachment\n";
}

void TestScopedNestingAndLogInjection() {
    ::setenv("LUNASERVER_LOG_JSON", "0", 1);
    Logger::setOutput(CaptureOutput);
    {
        std::lock_guard<std::mutex> lk(g_cap_mu);
        g_captured.clear();
    }

    assert(std::string(GetLogTraceId()).empty());
    {
        luna::ScopedTrace outer("gw-outer-1", "gw", 101);
        assert(std::string(GetLogTraceId()) == "gw-outer-1");
        LOG_INFO << "outer_msg";
        {
            luna::ScopedTrace inner("gw-inner-2", "gw", 202);
            assert(std::string(GetLogTraceId()) == "gw-inner-2");
            LOG_INFO << "inner_msg";
        }
        assert(std::string(GetLogTraceId()) == "gw-outer-1");
    }
    assert(std::string(GetLogTraceId()).empty());

    std::string plain_out;
    {
        std::lock_guard<std::mutex> lk(g_cap_mu);
        plain_out = g_captured;
        g_captured.clear();
    }
    assert(plain_out.find("[trace=gw-outer-1]") != std::string::npos);
    assert(plain_out.find("[trace=gw-inner-2]") != std::string::npos);

    // 验证 JSON 模式输出 trace_id 字段
    ::setenv("LUNASERVER_LOG_JSON", "1", 1);
    {
        luna::ScopedTrace jt("gw-json-42", "gw", 777);
        LOG_INFO << "json_msg";
    }
    ::unsetenv("LUNASERVER_LOG_JSON");

    std::string json_out;
    {
        std::lock_guard<std::mutex> lk(g_cap_mu);
        json_out = g_captured;
        g_captured.clear();
    }
    assert(json_out.find("\"trace_id\":\"gw-json-42\"") != std::string::npos);
    assert(json_out.find("\"player_id\":777") != std::string::npos);

    // 验证线程隔离
    std::string worker_seen;
    {
        luna::ScopedTrace main_tr("main-only-1");
        std::thread t([&] { worker_seen = GetLogTraceId(); });
        t.join();
    }
    assert(worker_seen.empty());
    std::cout << "PASS: scoped trace nesting, log injection, thread isolation\n";
}

}  // namespace

int main() {
    TestGenerateAndSanitize();
    TestScopedNestingAndLogInjection();
    std::cout << "trace_context_test PASS\n";
    return 0;
}
