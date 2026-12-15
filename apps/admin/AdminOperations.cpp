/**
 * @brief GM 与运维请求。各分支保留原来的方法检查、GM 会话校验与响应格式。
 */
#include "admin/MonitorApiRoutes.h"
#include "admin/AdminHttpUtil.h"
#include "admin/GmAdmin.h"
#include "bootstrap/BootstrapState.h"
#include "bootstrap/Role.h"

#include "ConfigTableCenter.h"
#include "EconomyLedger.h"
#include "FormalMode.h"
#include "GmAuditLog.h"
#include "LogicFailoverGuard.h"
#include "Logging.h"
#include "MailService.h"
#include "MailTypes.h"
#include "MaintenanceGate.h"
#include "NodeDrainController.h"
#include "ProcessEnvConfig.h"

#include <cstdlib>
#include <memory>
#include <unordered_set>
#include <utility>

namespace admin_http {
namespace {

// 仅复用监控 API 的响应格式。各路由仍在原位置判断 GM 会话并立即返回。
void SendInvalidGmSession(HttpResponse *response) {
    Json::Value e;
    e["ok"] = false;
    e["error_code"] = "PERMISSION_DENIED";
    e["message"] = "gm_session_invalid";
    SendJson(response, e, HttpResponse::HttpStatusCode::k403Forbidden);
}


bool HandleMailDelivery(const HttpRequest &request, HttpResponse *response,
                  const std::string &url) {
    if (url == "/api/gm/mail/deliver" && request.method() == HttpRequest::Method::kPost) {
        const std::string sid = GmSidFromRequest(request);
        if (!GmSessionValid(sid)) {
            SendInvalidGmSession(response);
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
    return false;
}

bool HandleMaintenance(const HttpRequest &request, HttpResponse *response,
                  const std::string &url) {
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
                SendInvalidGmSession(response);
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
    return false;
}

bool HandleAudit(const HttpRequest &request, HttpResponse *response,
                  const std::string &url) {
    if (url == "/api/gm/audit" && request.method() == HttpRequest::Method::kGet) {
        if (!AdminHttpEnabled()) {
            SendPlain(response, "admin disabled", HttpResponse::HttpStatusCode::k403Forbidden);
            return true;
        }
        const std::string sid = GmSidFromRequest(request);
        if (!GmSessionValid(sid)) {
            SendInvalidGmSession(response);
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
    return false;
}

bool HandleConfig(const HttpRequest &request, HttpResponse *response,
                  const std::string &url) {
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
            SendInvalidGmSession(response);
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
    return false;
}

bool HandleLedger(const HttpRequest &request, HttpResponse *response,
                  const std::string &url) {
    if (url == "/api/admin/economy/ledger" && request.method() == HttpRequest::Method::kGet) {
        if (!AdminHttpEnabled()) {
            SendPlain(response, "admin disabled", HttpResponse::HttpStatusCode::k403Forbidden);
            return true;
        }
        const std::string sid = GmSidFromRequest(request);
        if (!GmSessionValid(sid)) {
            SendInvalidGmSession(response);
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
    return false;
}

bool HandleDrain(const HttpRequest &request, HttpResponse *response,
                  const std::string &url) {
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
                SendInvalidGmSession(response);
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
    return false;
}

bool HandleLogicHealth(const HttpRequest &request, HttpResponse *response,
                  const std::string &url) {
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
    return false;
}

}  // namespace


bool HandleOperations(const HttpRequest &request, HttpResponse *response, const std::string &url) {
    return HandleMailDelivery(request, response, url) ||
           HandleMaintenance(request, response, url) ||
           HandleAudit(request, response, url) ||
           HandleConfig(request, response, url) ||
           HandleLedger(request, response, url) ||
           HandleDrain(request, response, url) ||
           HandleLogicHealth(request, response, url);
}

}  // namespace admin_http
