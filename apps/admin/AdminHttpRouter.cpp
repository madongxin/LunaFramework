/**
 * 管理口路径分发。鉴权在 HttpServer；此处按 URL 调 ClusterMonitor / GmAdmin / 健康检查等。
 *
 * 分区大致：
 *   /login /gm          — 需 ENABLE_ADMIN
 *   /metrics 与诊断     — Prometheus 文本、AOI/连接诊断
 *   /api/prometheus/... — 监控页代理查询
 *   /health/... /api/...— live/ready/version/cluster/monitor
 *   静态页 /monitor 等
 */
#include "admin/AdminHttpRouter.h"
#include "bootstrap/Role.h"

#include "admin/MonitorApiRoutes.h"
#include "admin/AdminHttpUtil.h"
#include "bootstrap/BootstrapEnvConfig.h"
#include "bootstrap/BootstrapState.h"
#include "admin/ClusterMonitor.h"
#include "admin/GmAdmin.h"

#include "ProcessEnvConfig.h"

#include "AoiEvidence.h"
#include "FormalMode.h"
#include "GmAuditLog.h"
#include "LunaServerPaths.h"
#include "HealthDeps.h"
#include "Logging.h"
#include "MapLineView.h"
#include "OpsMetrics.h"
#include "PrometheusMetrics.h"
#include "ResourceWatchdog.h"
#include "SafePath.h"
#include "ServiceHealth.h"

#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_set>

#include "GatewayConnRegistry.h"
#include "PlacementStore.h"
#include "SessionStore.h"

// ---------------------------------------------------------------------------
// 统一回调：顺序匹配路径，先匹配先生效
// ---------------------------------------------------------------------------
namespace {

bool AdminHandleAuthRoutes(const HttpRequest &request, HttpResponse *response, bool head_only,
                           const std::string &url) {
    // ----- 危险管理：登录发 gm_sid Cookie；asan 账号可触发崩溃 -----

    if (url == "/login" && request.method() == HttpRequest::Method::kPost) {
        if (!AdminHttpEnabled()) {
            SendPlain(response, "admin disabled", HttpResponse::HttpStatusCode::k403Forbidden);
            return true;
        }
#if defined(LUNASERVER_ENABLE_FIXED_ADMIN_PASSWORDS) && LUNASERVER_ENABLE_FIXED_ADMIN_PASSWORDS
        const std::string user = UrlParam(request, "username");
        const std::string pass = UrlParam(request, "password");
        // 仅显式编译开启 LUNASERVER_ENABLE_FIXED_ADMIN_PASSWORDS=ON 时允许（仅调试环境使用）。
        if (user == "demo" && pass == "demo") {
            const std::string sid = NewGmSessionId();
            response->AddHeader("Set-Cookie", "gm_sid=" + sid + "; Path=/");
            SendHtml(response, "<html><body>login ok <a href=\"/gm\">GM</a></body></html>",
                     head_only);
        } else if (user == "asan" && pass == "asan") {
            // ASan 触发接口默认关闭；需显式 LUNASERVER_ENABLE_ASAN_CRASH=1
            if (!EnableAsanCrashFromEnv()) {
                SendPlain(response, "asan crash disabled",
                          HttpResponse::HttpStatusCode::k403Forbidden);
                return true;
            }
            CrashUseAfterFree();
            SendPlain(response, "never");
        } else {
            SendPlain(response, "login failed", HttpResponse::HttpStatusCode::k403Forbidden);
        }
#else
        SendPlain(response, "fixed admin login disabled",
                  HttpResponse::HttpStatusCode::k403Forbidden);
#endif
        return true;
    }

    if (url == "/gm") {
        if (!AdminHttpEnabled()) {
            SendPlain(response, "admin disabled", HttpResponse::HttpStatusCode::k403Forbidden);
            return true;
        }
        const std::string sid = GmSidFromRequest(request);
        if (!GmSessionValid(sid)) {
            Json::Value e;
            e["error"] = "gm_session_invalid";
#if defined(LUNASERVER_ENABLE_FIXED_ADMIN_PASSWORDS) && LUNASERVER_ENABLE_FIXED_ADMIN_PASSWORDS
            e["hint"] = "POST /login with username=demo password=demo";
#else
            e["hint"] = "fixed admin passwords disabled at build time";
#endif
            SendJson(response, e, HttpResponse::HttpStatusCode::k403Forbidden);
            return true;
        }
        if (request.method() == HttpRequest::Method::kGet) {
            SendHtml(response, GmConsolePage(request, sid), head_only);
            return true;
        }
        if (request.method() == HttpRequest::Method::kPost) {
            const std::string cmd = UrlParam(request, "cmd");
            const Json::Value res = GmExecute(cmd);
            GmAuditEntry audit;
            audit.actor = "sid:" + sid.substr(0, 8);
            audit.source_ip = request.GetHeader("X-Forwarded-For");
            audit.action = "gm.exec";
            audit.target = cmd;
            Json::StreamWriterBuilder wb;
            wb["indentation"] = "";
            audit.detail_json = Json::writeString(wb, res);
            audit.ok = !res.isMember("error");
            if (!audit.ok)
                audit.error_code = "GM_CMD_ERROR";
            audit.trace_id = sid.substr(0, 8);
            GmAuditLog::Instance().Record(std::move(audit));
            SendJson(response, res);
            return true;
        }
        SendPlain(response, "method not allowed", HttpResponse::HttpStatusCode::k400BadRequest);
        return true;
    }

    return false;
}

bool AdminHandleMetricsDiagRoutes(const HttpRequest &request, HttpResponse *response,
                                  bool head_only, const std::string &url) {
    // ----- 本进程指标与诊断 -----

    if (url == "/metrics") {
        if (HasGameTcp(g_process_role)) {
            OpsMetrics::Instance().SetOnlinePlayers(
                GatewayConnRegistry::Instance().BoundPlayerCount());
        }
        if (RoleIn(g_process_role, {Role::Session, Role::All})) {
            if (SessionStore::Instance().Available()) {
                const int64_t online = SessionStore::Instance().OnlinePlayerCount();
                OpsMetrics::Instance().SetSessionOnlinePlayers(online);
                if (PlacementStore::Instance().Available()) {
                    const int64_t occ = PlacementStore::Instance().SumAllOccupancy(64);
                    OpsMetrics::Instance().SetLineOccupancyTotal(occ);
                    OpsMetrics::Instance().SetGhostOccupancy(occ > online ? occ - online : 0);
                }
            }
        }
        SendPrometheusMetrics(
            response, BuildPrometheusMetricsText(MapLineView::PrometheusTextForThisProcess()),
            head_only);
        return true;
    }
    if (url == "/aoi/visible") {
        SendPlain(response, AoiVisibleJson());
        return true;
    }
    if (url == "/conn/stalled") {
        int n = std::atoi(UrlParam(request, "n").c_str());
        SendPlain(response, AoiStalledJson(n));
        return true;
    }
    if (url == "/aoi/trace") {
        const uint64_t viewer = std::strtoull(UrlParam(request, "viewer").c_str(), nullptr, 10);
        const uint64_t subject = std::strtoull(UrlParam(request, "subject").c_str(), nullptr, 10);
        int limit = std::atoi(UrlParam(request, "n").c_str());
        SendPlain(response, AoiTraceJson(viewer, subject, limit));
        return true;
    }

    return false;
}


bool AdminHandleHealthClusterRoutes(const HttpRequest &request, HttpResponse *response,
                                    bool head_only, const std::string &url) {
    // ----- 存活/就绪/版本/集群/观察页 JSON -----

    if (url == "/health/live" || url == "/api/health" || url == "/api/liveness") {
        const bool live = ServiceHealth::Instance().IsLive(30);
        response->SetContentType("application/json");
        SendPlain(response, ServiceHealth::Instance().LivenessJson(),
                  live ? HttpResponse::HttpStatusCode::k200K
                       : HttpResponse::HttpStatusCode::k503ServiceUnavailable);
        return true;
    }
    // /health/ready|/api/readiness：依赖 + 注册就绪；未 ready 不得进 LB
    if (url == "/health/ready" || url == "/api/readiness") {
        const HealthDepsResult deps = EvaluateHealthDeps(ServiceHealth::Instance().service());
        const bool ok = ServiceHealth::Instance().ready() && deps.ok;
        response->SetContentType("application/json");
        SendPlain(response, ServiceHealth::Instance().ReadinessJson(deps.ok, deps.detail),
                  ok ? HttpResponse::HttpStatusCode::k200K
                     : HttpResponse::HttpStatusCode::k503ServiceUnavailable);
        return true;
    }
    if (url == "/api/version") {
        response->SetContentType("application/json");
        SendPlain(response, ServiceHealth::Instance().VersionJson());
        return true;
    }
    if (url == "/api/cluster" || url == "/api/cluster/status") {
        SendJson(response, BuildClusterStatusJson());
        return true;
    }
    if (url == "/api/monitor/live") {
        SendJson(response, BuildMonitorLiveJson());
        return true;
    }
    if (url == "/api/stats") {
        Json::Value j;
        j["watchdog"] = ResourceWatchdog::Instance().LastSampleJson();
        const std::string hist = UrlParam(request, "history");
        if (!hist.empty())
            j["history"] = ResourceWatchdog::Instance().HistoryJson(std::atoi(hist.c_str()));
        SendJson(response, j);
        return true;
    }
    if (url == "/api/game/status") {
        Json::Value j;
        j["enabled"] = g_game_port > 0;
        j["port"] = g_game_port;
        SendJson(response, j);
        return true;
    }
    if (url == "/api/gateway") {
        const char *host = AdvertiseHostEnvRaw();
        if (!host || !host[0])
            host = "127.0.0.1";
        int port = g_game_port;
        if (const char *ep = PublicGamePortEnvRaw()) {
            const int parsed = std::atoi(ep);
            if (parsed > 0)
                port = parsed;
        }
        Json::Value j;
        j["gateway"] = std::string(host) + ":" + std::to_string(port);
        j["host"] = host;
        j["port"] = port;
        j["tls"] = false;
        SendJson(response, j);
        return true;
    }
    if (url == "/api/redis/status") {
        Json::Value j;
        j["enabled"] = true;
        j["available"] = SessionStore::Instance().Available();
        SendJson(response, j);
        return true;
    }
    if (url == "/api/echo") {
        Json::Value j;
        j["url"] = url;
        j["body"] = request.body();
        SendJson(response, j);
        return true;
    }

    return false;
}

bool AdminHandleStaticRoutes(const HttpRequest &request, HttpResponse *response, bool head_only,
                             const std::string &url) {
    // ----- 静态 HTML（monitor.html 等来自 static/）-----

    if (url == "/" || url == "/index.html") {
        std::string body = ReadFile(LunaServerPaths::StaticRoot() + "/index.html");
        if (body.empty())
            body = "<html><body><h3>LunaServer</h3><ul>"
                   "<li><a href=\"/monitor\">monitor</a></li>"
                   "<li><a href=\"/metrics\">metrics</a></li>"
                   "<li><a href=\"/gm\">gm</a></li></ul></body></html>";
        SendHtml(response, body, head_only);
        return true;
    }
    if (url == "/monitor" || url == "/monitor.html") {
        std::string body = ReadFile(LunaServerPaths::StaticRoot() + "/monitor.html");
        if (body.empty())
            body = "<html><body>缺少 static/monitor.html</body></html>";
        SendHtml(response, body, head_only);
        return true;
    }

    if (url.size() > 1 && url[0] == '/') {
        std::string path;
        if (!SafeJoinUnderRoot(LunaServerPaths::StaticRoot(), url.substr(1), &path)) {
            response->SetStatusCode(HttpResponse::HttpStatusCode::k404NotFound);
            response->SetStatusMessage("Not Found");
            response->SetCloseConnection(true);
            return true;
        }
        std::string body = ReadFile(path);
        if (!body.empty()) {
            SendHtml(response, body, head_only);
            return true;
        }
    }

    return false;
}

bool AdminDispatchRoutes(const HttpRequest &request, HttpResponse *response, bool head_only,
                         const std::string &url) {
    if (AdminHandleAuthRoutes(request, response, head_only, url))
        return true;
    if (AdminHandleMetricsDiagRoutes(request, response, head_only, url))
        return true;
    if (admin_http::HandleMonitorApiRoutes(request, response, head_only, url))
        return true;
    if (AdminHandleHealthClusterRoutes(request, response, head_only, url))
        return true;
    if (AdminHandleStaticRoutes(request, response, head_only, url))
        return true;
    return false;
}

}  // namespace

void HttpResponseCallback(const HttpRequest &request, HttpResponse *response) {
    const bool head_only = (request.method() == HttpRequest::Method::kHead);
    const std::string &url = request.url();

    if (AdminDispatchRoutes(request, response, head_only, url))
        return;

    response->SetStatusCode(HttpResponse::HttpStatusCode::k404NotFound);
    response->SetStatusMessage("Not Found");
    response->SetCloseConnection(true);
}
