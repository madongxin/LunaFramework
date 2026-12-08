/**
 * GM 会话 Cookie、危险调试命令与崩溃触发器。
 * 路由层须 LUNASERVER_ENABLE_ADMIN=1；勿对公网开放。
 */
#include "bootstrap/GmAdmin.h"

#include "MaintenanceGate.h"
#include "ProcSelfStats.h"
#include "ResourceWatchdog.h"

#include <cstring>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <unordered_set>

namespace {

std::mutex g_gm_sess_mu;
std::unordered_set<std::string> g_gm_sessions;

}  // namespace

// ----- GM 登录态（进程内 set，重启失效）-----
std::string NewGmSessionId() {
    static const char hex[] = "0123456789abcdef";
    std::random_device rd;
    std::mt19937 gen(rd());
    for (int t = 0; t < 100; ++t) {
        std::string s(32, '0');
        for (char &c : s)
            c = hex[gen() & 0xf];
        std::lock_guard<std::mutex> lk(g_gm_sess_mu);
        if (!g_gm_sessions.count(s)) {
            g_gm_sessions.insert(s);
            return s;
        }
    }
    return "gm_fallback";
}

bool GmSessionValid(const std::string &sid) {
    if (sid.empty())
        return false;
    std::lock_guard<std::mutex> lk(g_gm_sess_mu);
    return g_gm_sessions.count(sid) > 0;
}

std::string GmSidFromRequest(const HttpRequest &request) {
    const std::string cookie = request.GetHeader("Cookie");
    const std::string key = "gm_sid=";
    const auto p = cookie.find(key);
    if (p == std::string::npos)
        return "";
    const auto end = cookie.find(';', p);
    return cookie.substr(p + key.size(),
                         end == std::string::npos ? std::string::npos : end - p - key.size());
}

// ----- GM 控制台页与命令执行 -----
std::string GmConsolePage(const HttpRequest &, const std::string &sid) {
    std::ostringstream os;
    os << "<!DOCTYPE html><html><head><meta charset=\"UTF-8\"><title>GM</title></head><body>"
       << "<p>gm_sid=" << sid << "</p>"
       << "<form method=\"post\" action=\"/gm\"><input name=\"cmd\" size=\"48\" "
          "placeholder=\"help / stat / watch / hcpu / hcpu_stop\"/> "
       << "<button type=\"submit\">run</button></form>"
       << "<p><a href=\"/\">home</a> | <a href=\"/monitor\">monitor</a></p></body></html>";
    return os.str();
}

Json::Value GmExecute(const std::string &cmd) {
    Json::Value root;
    if (cmd == "help") {
        root["help"] = "stat watch history proc_line maintenance [status|on <notice>|off]";
        return root;
    }
    if (cmd == "maintenance" || cmd == "maintenance status") {
        const auto s = MaintenanceGate::Instance().Snapshot();
        root["enabled"] = s.enabled;
        root["allow_reconnect"] = s.allow_reconnect;
        root["eta_unix_sec"] = static_cast<Json::Int64>(s.eta_unix_sec);
        root["notice"] = s.notice;
        root["whitelist_count"] = static_cast<Json::UInt64>(s.whitelist_players.size());
        return root;
    }
    if (cmd == "maintenance off") {
        MaintenanceGate::Instance().SetMaintenance(false);
        root["ok"] = true;
        root["enabled"] = false;
        return root;
    }
    if (cmd == "maintenance on" || cmd.rfind("maintenance on ", 0) == 0) {
        const std::string notice =
            cmd.size() > 15 ? cmd.substr(15) : std::string("server under maintenance");
        MaintenanceGate::Instance().SetMaintenance(true, notice);
        root["ok"] = true;
        root["enabled"] = true;
        root["notice"] = notice;
        return root;
    }
    if (cmd == "stat" || cmd == "watch") {
        root["last"] = ResourceWatchdog::Instance().LastSampleJson();
        root["trends"] = ResourceWatchdog::Instance().AnalyzeTrends();
        return root;
    }
    if (cmd == "history") {
        root["history"] = ResourceWatchdog::Instance().HistoryJson(120);
        return root;
    }
    if (cmd == "proc_line") {
        ProcResourceSnapshot s;
        FillProcResourceSnapshot(&s);
        root["line"] = ProcResourceSnapshotFormatLine(s);
        return root;
    }
    root["error"] = "unknown cmd";
    return root;
}

// ----- 仅调试：故意崩溃（需 ENABLE_ASAN_CRASH 等显式开关）-----
static int *g_uaf_ptr = nullptr;

void CrashUseAfterFree() {
    // 故意先释放再写。顺序不能改成 unique_ptr，否则不再是 use-after-free。
    delete g_uaf_ptr;
    g_uaf_ptr = new int(42);
    *g_uaf_ptr = 1;
    delete g_uaf_ptr;
    g_uaf_ptr = nullptr;
}

void crash_stack_overflow(int depth);

void trigger_stack_overflow() { crash_stack_overflow(0); }

void crash_stack_overflow(int depth) {
    char buf[1024 * 64];
    memset(buf, depth, sizeof(buf));
    crash_stack_overflow(depth + 1);
}
