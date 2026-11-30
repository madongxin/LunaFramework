/**
 * @file ClusterMonitor.cpp
 * @brief Prometheus 查询代理。清单与抓取在同目录的另外两个翻译单元。
 */
#include "bootstrap/ClusterMonitor.h"
#include "bootstrap/AdminHttpUtil.h"
#include "PrometheusClient.h"
#include <atomic>
#include <string>

// 监控页的 Prometheus 查询是同步的。同时最多 4 个，给 /monitor、/api/cluster、/api/monitor/live 留出线程。
struct PromQuerySlot {
    bool held = false;
    PromQuerySlot() {
        int cur = inflight().load(std::memory_order_relaxed);
        while (cur < 4) {
            if (inflight().compare_exchange_weak(cur, cur + 1, std::memory_order_acq_rel)) {
                held = true;
                return;
            }
        }
    }
    ~PromQuerySlot() {
        if (held)
            inflight().fetch_sub(1, std::memory_order_acq_rel);
    }
    static std::atomic<int> &inflight() {
        static std::atomic<int> n{0};
        return n;
    }
};

// ----- /api/prometheus/query(_range)：限流后转发 Prometheus -----
void HandlePrometheusInstant(const HttpRequest &request, HttpResponse *response, bool head_only) {
    PromQuerySlot slot;
    if (!slot.held) {
        SendPlain(response, "prometheus busy",
                  HttpResponse::HttpStatusCode::k503ServiceUnavailable);
        return;
    }
    std::string q = UrlDecodeParam(UrlParam(request, "q"));
    if (q.empty())
        q = UrlDecodeParam(UrlParam(request, "query"));
    if (q.empty()) {
        SendPlain(response, "missing query param q", HttpResponse::HttpStatusCode::k400BadRequest);
        return;
    }
    const auto r = PrometheusInstantQuery(q);
    if (!r.error.empty()) {
        SendPlain(response, r.error, HttpResponse::HttpStatusCode::k500internalServerError);
        return;
    }
    response->SetStatusCode(static_cast<HttpResponse::HttpStatusCode>(r.http_status));
    response->SetStatusMessage("OK");
    response->SetContentType("application/json");
    response->SetContentLength(static_cast<int>(head_only ? 0 : r.body.size()));
    response->SetBody(head_only ? "" : r.body);
}

void HandlePrometheusRange(const HttpRequest &request, HttpResponse *response, bool head_only) {
    PromQuerySlot slot;
    if (!slot.held) {
        SendPlain(response, "prometheus busy",
                  HttpResponse::HttpStatusCode::k503ServiceUnavailable);
        return;
    }
    std::string q = UrlDecodeParam(UrlParam(request, "q"));
    if (q.empty())
        q = UrlDecodeParam(UrlParam(request, "query"));
    const std::string start = UrlDecodeParam(UrlParam(request, "start"));
    const std::string end = UrlDecodeParam(UrlParam(request, "end"));
    const std::string step = UrlDecodeParam(UrlParam(request, "step"));
    if (q.empty() || start.empty() || end.empty() || step.empty()) {
        SendPlain(response, "need q,start,end,step", HttpResponse::HttpStatusCode::k400BadRequest);
        return;
    }
    const auto r = PrometheusQueryRange(q, start, end, step);
    if (!r.error.empty()) {
        SendPlain(response, r.error, HttpResponse::HttpStatusCode::k500internalServerError);
        return;
    }
    response->SetStatusCode(static_cast<HttpResponse::HttpStatusCode>(r.http_status));
    response->SetStatusMessage("OK");
    response->SetContentType("application/json");
    response->SetContentLength(static_cast<int>(head_only ? 0 : r.body.size()));
    response->SetBody(head_only ? "" : r.body);
}
