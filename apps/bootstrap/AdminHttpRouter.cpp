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
#include "bootstrap/AdminHttpRouter.h"
#include "bootstrap/Role.h"

namespace {
constexpr const char kMetricsTableName[] = "lunaserver_metrics";
}

#include "bootstrap/AdminHttpUtil.h"
#include "bootstrap/BootstrapEnvConfig.h"
#include "bootstrap/BootstrapState.h"
#include "bootstrap/ClusterMonitor.h"
#include "bootstrap/GmAdmin.h"

#include "ProcessEnvConfig.h"

#include "AoiEvidence.h"
#include "ConfigTableCenter.h"
#include "FormalMode.h"
#include "GmAuditLog.h"
#include "LunaServerPaths.h"
#include "HealthDeps.h"
#include "Logging.h"
#include "LogicFailoverGuard.h"
#include "MaintenanceGate.h"
#include "MapLineView.h"
#include "NodeDrainController.h"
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

#include "ConnectionPool.h"
#include "EconomyLedger.h"
#include "MetricsDbWriter.h"
#include "SchemaMigrationStore.h"
#include "MailService.h"
#include "MailTypes.h"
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

bool AdminHandleMonitorApiRoutes(const HttpRequest &request, HttpResponse *response, bool head_only,
                                 const std::string &url) {
    // ----- 监控页：Prometheus 代理 + DB/GM API -----

    if (url == "/api/prometheus/query") {
        HandlePrometheusInstant(request, response, head_only);
        return true;
    }
    if (url == "/api/prometheus/query_range") {
        HandlePrometheusRange(request, response, head_only);
        return true;
    }
    if (url == "/api/db/ping") {
        Json::Value j;
        auto *pool = ConnectionPool::getconnectionPool();
        j["ok"] = pool->isInitialized();
        j["dbname"] = pool->dbname();
        j["table"] = kMetricsTableName;
        j["flush_interval_sec"] = 10;
        if (pool->isInitialized()) {
            MetricsHistoryQuery q;
            if (MetricsDbWriter::Instance().QueryHistory(1, 1, &q)) {
                j["row_count"] = static_cast<Json::UInt64>(q.total_rows);
                if (q.last_ts_unix)
                    j["last_ts_unix"] = static_cast<Json::Int64>(q.last_ts_unix);
                if (!q.error.empty())
                    j["error"] = q.error;
            }
        }
        SendJson(response, j);
        return true;
    }
    if (url == "/api/db/schema") {
        std::string mig_dir = MigrationsDirFromEnv();
        if (mig_dir.empty()) {
            std::string resolved;
            if (LunaServerPaths::ResolveProjectSubdir("config/migrations", &resolved))
                mig_dir = std::move(resolved);
            else
                mig_dir = "config/migrations";
        }
        const SchemaVerifyReport rep = SchemaMigrationStore::Instance().VerifyDatabase(mig_dir);
        Json::Value j;
        j["ok"] = rep.ok;
        j["db_available"] = rep.db_available;
        j["expected_max_version"] = rep.expected_max_version;
        j["applied_max_version"] = rep.applied_max_version;
        j["summary"] = rep.summary;
        Json::Value missing(Json::arrayValue);
        for (int v : rep.missing_versions)
            missing.append(v);
        j["missing_versions"] = missing;
        Json::Value drifts(Json::arrayValue);
        for (const auto &m : rep.checksum_mismatches) {
            Json::Value dm;
            dm["version"] = m.version;
            dm["name"] = m.name;
            dm["expected"] = m.expected_checksum;
            dm["applied"] = m.applied_checksum;
            drifts.append(dm);
        }
        j["checksum_mismatches"] = drifts;
        SendJson(response, j,
                 rep.ok ? HttpResponse::HttpStatusCode::k200K
                        : HttpResponse::HttpStatusCode::k503ServiceUnavailable);
        return true;
    }
    if (url == "/api/metrics/history") {
        int hours = 6;
        int limit = 500;
        const std::string hs = UrlParam(request, "hours");
        const std::string ls = UrlParam(request, "limit");
        if (!hs.empty())
            hours = std::atoi(hs.c_str());
        if (!ls.empty())
            limit = std::atoi(ls.c_str());
        MetricsHistoryQuery q;
        MetricsDbWriter::Instance().QueryHistory(hours, limit, &q);
        Json::Value j;
        j["ok"] = q.ok;
        j["mysql"] = q.mysql;
        j["table"] = kMetricsTableName;
        j["hours"] = hours;
        j["limit"] = limit;
        j["row_count"] = static_cast<Json::UInt64>(q.total_rows);
        j["last_ts_unix"] = static_cast<Json::Int64>(q.last_ts_unix);
        j["point_n"] = static_cast<Json::UInt>(q.points.size());
        if (!q.error.empty())
            j["error"] = q.error;
        if (!q.mysql) {
            j["hint"] = "Formal 下落库只在 GameDB 进程；请打开 GameDB HTTP（默认 8094）/monitor";
        }
        Json::Value arr(Json::arrayValue);
        for (const auto &p : q.points) {
            Json::Value e;
            e["t"] = static_cast<Json::Int64>(p.ts_unix);
            e["cpu_seconds_total"] = p.cpu_seconds_total;
            e["rss_bytes"] = static_cast<Json::Int64>(p.rss_bytes);
            e["rss_kb"] = static_cast<Json::Int64>(p.rss_bytes / 1024);
            e["vm_size_bytes"] = static_cast<Json::Int64>(p.vm_size_bytes);
            e["open_fds"] = p.open_fds;
            e["process_threads"] = p.process_threads;
            e["eventloop_tick_sec"] = p.eventloop_tick_sec;
            e["eventloop_tick_peak_sec"] = p.eventloop_tick_peak_sec;
            e["thread_states_json"] = p.thread_states_json;
            e["tcp_send_queue_bytes"] = static_cast<Json::UInt64>(p.tcp_send_queue_bytes);
            e["tcp_recv_queue_bytes"] = static_cast<Json::UInt64>(p.tcp_recv_queue_bytes);
            arr.append(e);
        }
        j["points"] = arr;
        SendJson(response, j);
        return true;
    }
    if (url == "/api/gm/mail/deliver" && request.method() == HttpRequest::Method::kPost) {
        const std::string sid = GmSidFromRequest(request);
        if (!GmSessionValid(sid)) {
            Json::Value e;
            e["ok"] = false;
            e["error_code"] = "PERMISSION_DENIED";
            e["message"] = "gm_session_invalid";
            SendJson(response, e, HttpResponse::HttpStatusCode::k403Forbidden);
            return true;
        }
        Json::Value root;
        Json::CharReaderBuilder b;
        std::string errs;
        const std::string &body = request.body();
        std::unique_ptr<Json::CharReader> reader(b.newCharReader());
        Json::Value out;
        if (!reader->parse(body.data(), body.data() + body.size(), &root, &errs)) {
            out["ok"] = false;
            out["error_code"] = "INVALID_ARGUMENT";
            out["message"] = "invalid json: " + errs;
            SendJson(response, out, HttpResponse::HttpStatusCode::k400BadRequest);
            return true;
        }
        mail::DeliverRequest d;
        d.source_system = root.get("source_system", "gm").asString();
        d.business_key = root.get("business_key", "").asString();
        d.receiver_type = root.get("receiver_type", "ROLE").asString();
        d.receiver_id = root.get("receiver_id", 0).asUInt64();
        d.template_id = root.get("template_id", "").asString();
        d.template_version = root.get("template_version", 1).asInt();
        d.category = root.get("category", "SYSTEM").asString();
        d.priority = root.get("priority", 0).asInt();
        d.sender_name = root.get("sender_name", "GM").asString();
        d.title = root.get("title", "").asString();
        d.body = root.get("body", "").asString();
        d.send_at = root.get("send_at", 0).asInt64();
        d.expire_at = root.get("expire_at", 0).asInt64();
        d.trace_id = root.get("trace_id", sid).asString();
        if (root.isMember("attachments") && root["attachments"].isArray()) {
            for (const auto &ja : root["attachments"]) {
                mail::DeliverAttachment a;
                a.asset_type = ja.get("asset_type", "ITEM").asString();
                a.asset_id = ja.get("asset_id", 0).asUInt64();
                a.count = ja.get("count", 0).asUInt();
                a.bind_type = ja.get("bind_type", "NONE").asString();
                a.payload = ja.get("payload", "").asString();
                d.attachments.push_back(a);
            }
        }
        uint64_t mail_id = 0;
        std::string ec, msg;
        const bool ok = MailService::Instance().Deliver(d, &mail_id, &ec, &msg);
        out["ok"] = ok;
        out["error_code"] = ec;
        out["message"] = msg;
        out["mail_id"] = static_cast<Json::UInt64>(mail_id);
        out["idempotent_hit"] = ok && msg.find("idempotent") != std::string::npos;
        LOG_INFO << "GM mail deliver actor_sid=" << sid.substr(0, 8)
                 << " receiver=" << d.receiver_id << " mail_id=" << mail_id << " ok=" << ok
                 << " code=" << ec;
        {
            GmAuditEntry audit;
            audit.actor = "sid:" + sid.substr(0, 8);
            audit.source_ip = request.GetHeader("X-Forwarded-For");
            audit.action = "gm.mail.deliver";
            audit.target = "player:" + std::to_string(d.receiver_id);
            Json::Value detail;
            detail["mail_id"] = static_cast<Json::UInt64>(mail_id);
            detail["business_key"] = d.business_key;
            detail["title"] = d.title;
            detail["attachments"] = static_cast<Json::UInt>(d.attachments.size());
            Json::StreamWriterBuilder wb;
            wb["indentation"] = "";
            audit.detail_json = Json::writeString(wb, detail);
            audit.ok = ok;
            audit.error_code = ec;
            audit.trace_id = d.trace_id;
            GmAuditLog::Instance().Record(std::move(audit));
        }
        SendJson(response, out,
                 ok ? HttpResponse::HttpStatusCode::k200K
                    : HttpResponse::HttpStatusCode::k400BadRequest);
        return true;
    }
    if (url == "/api/admin/maintenance") {
        if (request.method() == HttpRequest::Method::kGet) {
            const auto s = MaintenanceGate::Instance().Snapshot();
            Json::Value j;
            j["enabled"] = s.enabled;
            j["allow_reconnect"] = s.allow_reconnect;
            j["eta_unix_sec"] = static_cast<Json::Int64>(s.eta_unix_sec);
            j["notice"] = s.notice;
            j["whitelist_count"] = static_cast<Json::UInt64>(s.whitelist_players.size());
            SendJson(response, j);
            return true;
        }
        if (request.method() == HttpRequest::Method::kPost) {
            if (!AdminHttpEnabled()) {
                SendPlain(response, "admin disabled", HttpResponse::HttpStatusCode::k403Forbidden);
                return true;
            }
            const std::string sid = GmSidFromRequest(request);
            if (!GmSessionValid(sid)) {
                Json::Value e;
                e["ok"] = false;
                e["error_code"] = "PERMISSION_DENIED";
                e["message"] = "gm_session_invalid";
                SendJson(response, e, HttpResponse::HttpStatusCode::k403Forbidden);
                return true;
            }
            Json::Value root;
            Json::CharReaderBuilder rb;
            std::string errs;
            const std::string &body = request.body();
            std::unique_ptr<Json::CharReader> reader(rb.newCharReader());
            if (!reader->parse(body.data(), body.data() + body.size(), &root, &errs)) {
                Json::Value e;
                e["ok"] = false;
                e["error_code"] = "INVALID_ARGUMENT";
                e["message"] = "invalid json: " + errs;
                SendJson(response, e, HttpResponse::HttpStatusCode::k400BadRequest);
                return true;
            }
            const auto prev = MaintenanceGate::Instance().Snapshot();
            const bool enabled = root.isMember("enabled") ? root["enabled"].asBool() : prev.enabled;
            const std::string notice =
                root.isMember("notice") ? root["notice"].asString() : prev.notice;
            const int64_t eta = root.isMember("eta_unix_sec") ? root["eta_unix_sec"].asInt64()
                                                              : prev.eta_unix_sec;
            const bool allow_rec = root.isMember("allow_reconnect")
                                       ? root["allow_reconnect"].asBool()
                                       : prev.allow_reconnect;
            MaintenanceGate::Instance().SetMaintenance(enabled, notice, eta, allow_rec);
            if (root.isMember("whitelist") && root["whitelist"].isArray()) {
                std::unordered_set<uint64_t> wl;
                for (const auto &v : root["whitelist"])
                    if (v.asUInt64() > 0)
                        wl.insert(v.asUInt64());
                MaintenanceGate::Instance().SetWhitelist(wl);
            }
            if (root.isMember("whitelist_add") && root["whitelist_add"].isArray()) {
                for (const auto &v : root["whitelist_add"])
                    MaintenanceGate::Instance().AddWhitelistPlayer(v.asUInt64());
            }
            if (root.isMember("whitelist_remove") && root["whitelist_remove"].isArray()) {
                for (const auto &v : root["whitelist_remove"])
                    MaintenanceGate::Instance().RemoveWhitelistPlayer(v.asUInt64());
            }
            const auto cur = MaintenanceGate::Instance().Snapshot();
            Json::Value out;
            out["ok"] = true;
            out["enabled"] = cur.enabled;
            out["allow_reconnect"] = cur.allow_reconnect;
            out["eta_unix_sec"] = static_cast<Json::Int64>(cur.eta_unix_sec);
            out["notice"] = cur.notice;
            out["whitelist_count"] = static_cast<Json::UInt64>(cur.whitelist_players.size());
            {
                GmAuditEntry audit;
                audit.actor = "sid:" + sid.substr(0, 8);
                audit.source_ip = request.GetHeader("X-Forwarded-For");
                audit.action = "admin.maintenance.update";
                audit.target = g_process_role;
                Json::StreamWriterBuilder wb;
                wb["indentation"] = "";
                audit.detail_json = Json::writeString(wb, out);
                audit.ok = true;
                audit.trace_id = sid.substr(0, 8);
                GmAuditLog::Instance().Record(std::move(audit));
            }
            SendJson(response, out);
            return true;
        }
        SendPlain(response, "method not allowed", HttpResponse::HttpStatusCode::k400BadRequest);
        return true;
    }
    if (url == "/api/gm/audit" && request.method() == HttpRequest::Method::kGet) {
        if (!AdminHttpEnabled()) {
            SendPlain(response, "admin disabled", HttpResponse::HttpStatusCode::k403Forbidden);
            return true;
        }
        const std::string sid = GmSidFromRequest(request);
        if (!GmSessionValid(sid)) {
            Json::Value e;
            e["ok"] = false;
            e["error_code"] = "PERMISSION_DENIED";
            e["message"] = "gm_session_invalid";
            SendJson(response, e, HttpResponse::HttpStatusCode::k403Forbidden);
            return true;
        }
        size_t limit = 50;
        const std::string ls = UrlParam(request, "limit");
        if (!ls.empty()) {
            const int parsed = std::atoi(ls.c_str());
            if (parsed > 0 && parsed <= 512)
                limit = static_cast<size_t>(parsed);
        }
        const auto rows = GmAuditLog::Instance().Recent(limit);
        Json::Value out;
        out["ok"] = true;
        out["count"] = static_cast<Json::UInt>(rows.size());
        Json::Value arr(Json::arrayValue);
        for (const auto &r : rows) {
            Json::Value item;
            item["ts_unix_ms"] = static_cast<Json::Int64>(r.ts_unix_ms);
            item["actor"] = r.actor;
            item["source_ip"] = r.source_ip;
            item["action"] = r.action;
            item["target"] = r.target;
            item["detail_json"] = r.detail_json;
            item["ok"] = r.ok;
            item["error_code"] = r.error_code;
            item["trace_id"] = r.trace_id;
            arr.append(item);
        }
        out["entries"] = arr;
        SendJson(response, out);
        return true;
    }
    if (url == "/api/admin/config/status" && request.method() == HttpRequest::Method::kGet) {
        const auto st = ConfigTableCenter::Instance().Status();
        Json::Value out;
        out["version"] = static_cast<Json::UInt64>(st.version);
        out["last_reload_unix_ms"] = static_cast<Json::Int64>(st.last_reload_unix_ms);
        out["reload_ok_count"] = static_cast<Json::UInt64>(st.reload_ok_count);
        out["reload_fail_count"] = static_cast<Json::UInt64>(st.reload_fail_count);
        out["item_count"] = static_cast<Json::UInt64>(st.item_count);
        out["skill_count"] = static_cast<Json::UInt64>(st.skill_count);
        out["buff_count"] = static_cast<Json::UInt64>(st.buff_count);
        out["monster_count"] = static_cast<Json::UInt64>(st.monster_count);
        out["spawn_count"] = static_cast<Json::UInt64>(st.spawn_count);
        out["tables_dir"] = st.tables_dir;
        out["bundle_sha256"] = st.bundle_sha256;
        out["last_error"] = st.last_error;
        SendJson(response, out);
        return true;
    }
    if (url == "/api/admin/config/reload" && request.method() == HttpRequest::Method::kPost) {
        if (!AdminHttpEnabled()) {
            SendPlain(response, "admin disabled", HttpResponse::HttpStatusCode::k403Forbidden);
            return true;
        }
        const std::string sid = GmSidFromRequest(request);
        if (!GmSessionValid(sid)) {
            Json::Value e;
            e["ok"] = false;
            e["error_code"] = "PERMISSION_DENIED";
            e["message"] = "gm_session_invalid";
            SendJson(response, e, HttpResponse::HttpStatusCode::k403Forbidden);
            return true;
        }
        std::string err;
        const bool ok = ConfigTableCenter::Instance().Reload(&err);
        const auto st = ConfigTableCenter::Instance().Status();
        Json::Value out;
        out["ok"] = ok;
        out["version"] = static_cast<Json::UInt64>(st.version);
        out["bundle_sha256"] = st.bundle_sha256;
        out["item_count"] = static_cast<Json::UInt64>(st.item_count);
        out["skill_count"] = static_cast<Json::UInt64>(st.skill_count);
        out["buff_count"] = static_cast<Json::UInt64>(st.buff_count);
        out["monster_count"] = static_cast<Json::UInt64>(st.monster_count);
        out["spawn_count"] = static_cast<Json::UInt64>(st.spawn_count);
        if (!ok)
            out["error"] = err;
        {
            GmAuditEntry audit;
            audit.actor = "sid:" + sid.substr(0, 8);
            audit.source_ip = request.GetHeader("X-Forwarded-For");
            audit.action = "admin.config.reload";
            audit.target = st.tables_dir;
            Json::StreamWriterBuilder wb;
            wb["indentation"] = "";
            audit.detail_json = Json::writeString(wb, out);
            audit.ok = ok;
            audit.error_code = ok ? "" : "CONFIG_RELOAD_FAILED";
            audit.trace_id = sid.substr(0, 8);
            GmAuditLog::Instance().Record(std::move(audit));
        }
        SendJson(response, out,
                 ok ? HttpResponse::HttpStatusCode::k200K
                    : HttpResponse::HttpStatusCode::k400BadRequest);
        return true;
    }
    if (url == "/api/admin/economy/ledger" && request.method() == HttpRequest::Method::kGet) {
        if (!AdminHttpEnabled()) {
            SendPlain(response, "admin disabled", HttpResponse::HttpStatusCode::k403Forbidden);
            return true;
        }
        const std::string sid = GmSidFromRequest(request);
        if (!GmSessionValid(sid)) {
            Json::Value e;
            e["ok"] = false;
            e["error_code"] = "PERMISSION_DENIED";
            e["message"] = "gm_session_invalid";
            SendJson(response, e, HttpResponse::HttpStatusCode::k403Forbidden);
            return true;
        }
        size_t limit = 50;
        const std::string ls = UrlParam(request, "limit");
        if (!ls.empty()) {
            const int parsed = std::atoi(ls.c_str());
            if (parsed > 0 && parsed <= 1024)
                limit = static_cast<size_t>(parsed);
        }
        const uint64_t pid = std::strtoull(UrlParam(request, "player_id").c_str(), nullptr, 10);
        const auto rows = pid > 0 ? EconomyLedger::Instance().RecentForPlayer(pid, limit)
                                  : EconomyLedger::Instance().Recent(limit);
        Json::Value out;
        out["ok"] = true;
        out["count"] = static_cast<Json::UInt>(rows.size());
        Json::Value arr(Json::arrayValue);
        for (const auto &r : rows) {
            Json::Value item;
            item["ts_unix_ms"] = static_cast<Json::Int64>(r.ts_unix_ms);
            item["player_id"] = static_cast<Json::UInt64>(r.player_id);
            item["asset_type"] = r.asset_type;
            item["asset_id"] = static_cast<Json::UInt>(r.asset_id);
            item["delta"] = static_cast<Json::Int64>(r.delta);
            item["balance_before"] = static_cast<Json::UInt64>(r.balance_before);
            item["balance_after"] = static_cast<Json::UInt64>(r.balance_after);
            item["asset_version"] = static_cast<Json::UInt64>(r.asset_version);
            item["source"] = r.source;
            item["idempotency_key"] = r.idempotency_key;
            item["trace_id"] = r.trace_id;
            arr.append(item);
        }
        out["entries"] = arr;
        SendJson(response, out);
        return true;
    }
    if (url == "/api/admin/drain") {
        if (request.method() == HttpRequest::Method::kGet) {
            const auto s = NodeDrainController::Instance().Snapshot();
            Json::Value j;
            j["state"] = NodeDrainController::StateName(s.state);
            j["reason"] = s.reason;
            j["started_unix_ms"] = static_cast<Json::Int64>(s.started_unix_ms);
            j["deadline_unix_ms"] = static_cast<Json::Int64>(s.deadline_unix_ms);
            j["active_count"] = static_cast<Json::UInt64>(s.active_count);
            j["drained"] = s.drained;
            SendJson(response, j);
            return true;
        }
        if (request.method() == HttpRequest::Method::kPost) {
            if (!AdminHttpEnabled()) {
                SendPlain(response, "admin disabled", HttpResponse::HttpStatusCode::k403Forbidden);
                return true;
            }
            const std::string sid = GmSidFromRequest(request);
            if (!GmSessionValid(sid)) {
                Json::Value e;
                e["ok"] = false;
                e["error_code"] = "PERMISSION_DENIED";
                e["message"] = "gm_session_invalid";
                SendJson(response, e, HttpResponse::HttpStatusCode::k403Forbidden);
                return true;
            }
            Json::Value root;
            Json::CharReaderBuilder rb;
            std::string errs;
            const std::string &body = request.body();
            std::unique_ptr<Json::CharReader> reader(rb.newCharReader());
            if (!body.empty() &&
                !reader->parse(body.data(), body.data() + body.size(), &root, &errs)) {
                Json::Value e;
                e["ok"] = false;
                e["message"] = "invalid json: " + errs;
                SendJson(response, e, HttpResponse::HttpStatusCode::k400BadRequest);
                return true;
            }
            const std::string act = root.get("action", "begin").asString();
            if (act == "cancel") {
                NodeDrainController::Instance().CancelDrain();
            } else {
                const std::string reason = root.get("reason", "admin_drain").asString();
                const int timeout_sec = root.get("timeout_sec", 30).asInt();
                NodeDrainController::Instance().BeginDrain(reason, timeout_sec);
            }
            const auto s = NodeDrainController::Instance().Snapshot();
            Json::Value out;
            out["ok"] = true;
            out["state"] = NodeDrainController::StateName(s.state);
            out["reason"] = s.reason;
            out["active_count"] = static_cast<Json::UInt64>(s.active_count);
            out["drained"] = s.drained;
            {
                GmAuditEntry audit;
                audit.actor = "sid:" + sid.substr(0, 8);
                audit.source_ip = request.GetHeader("X-Forwarded-For");
                audit.action = (act == "cancel") ? "admin.drain.cancel" : "admin.drain.begin";
                audit.target = g_process_role;
                Json::StreamWriterBuilder wb;
                wb["indentation"] = "";
                audit.detail_json = Json::writeString(wb, out);
                audit.ok = true;
                audit.trace_id = sid.substr(0, 8);
                GmAuditLog::Instance().Record(std::move(audit));
            }
            SendJson(response, out);
            return true;
        }
        SendPlain(response, "method not allowed", HttpResponse::HttpStatusCode::k400BadRequest);
        return true;
    }
    if (url == "/api/admin/logic_health" && request.method() == HttpRequest::Method::kGet) {
        const auto rows = LogicFailoverGuard::Instance().Snapshot();
        Json::Value out;
        out["ok"] = true;
        Json::Value arr(Json::arrayValue);
        for (const auto &r : rows) {
            Json::Value item;
            item["instance_id"] = r.instance_id;
            item["consecutive_failures"] = static_cast<Json::UInt>(r.consecutive_failures);
            item["total_failures"] = static_cast<Json::UInt64>(r.total_failures);
            item["last_error_code"] = r.last_error_code;
            item["quarantined"] = r.quarantined;
            item["quarantined_until_ms"] = static_cast<Json::Int64>(r.quarantined_until_ms);
            arr.append(item);
        }
        out["instances"] = arr;
        SendJson(response, out);
        return true;
    }
    // /health/live|/api/liveness|/api/health：进程 EventLoop 心跳存活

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
    if (AdminHandleMonitorApiRoutes(request, response, head_only, url))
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
