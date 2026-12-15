/**
 * @brief 管理端监控与运维请求。各分支保留原来的方法检查、GM 会话校验与响应格式。
 */
#include "admin/MonitorApiRoutes.h"
#include "admin/AdminHttpUtil.h"
#include "admin/ClusterMonitor.h"
#include "bootstrap/BootstrapEnvConfig.h"

#include "ConnectionPool.h"
#include "LunaServerPaths.h"
#include "MetricsDbWriter.h"
#include "SchemaMigrationStore.h"

#include <cstdlib>
#include <utility>

namespace admin_http {
namespace {

constexpr const char kMetricsTableName[] = "lunaserver_metrics";

bool HandleDatabase(const HttpRequest &/*request*/, HttpResponse *response,
                  const std::string &url) {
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
    return false;
}

bool HandleHistory(const HttpRequest &request, HttpResponse *response,
                  const std::string &url) {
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
    return false;
}


}  // namespace

bool HandleMonitorApiRoutes(const HttpRequest &request, HttpResponse *response, bool head_only,
                            const std::string &url) {
    // 先匹配代理查询，后续分组按原顺序短路。
    if (url == "/api/prometheus/query") {
        HandlePrometheusInstant(request, response, head_only);
        return true;
    }
    if (url == "/api/prometheus/query_range") {
        HandlePrometheusRange(request, response, head_only);
        return true;
    }
    return HandleDatabase(request, response, url) ||
           HandleHistory(request, response, url) ||

           HandleOperations(request, response, url);
}

}  // namespace admin_http
