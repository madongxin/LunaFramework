/**
 * @file maintenance_gm_audit_test.cpp
 * @brief MaintenanceGate 停服维护开关/白名单 + GmAuditLog 审计流水 + ERR_MAINTENANCE 单测
 */

#include "ConnectionPool.h"
#include "admin/AdminHttpRouter.h"
#include "GmAuditLog.h"
#include "MaintenanceGate.h"
#include "PublicError.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <json/json.h>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

void TestMaintenanceGate() {
    auto &gate = MaintenanceGate::Instance();
    gate.ResetForTest();

    std::string msg;
    assert(!gate.IsEnabled());
    assert(gate.AllowLogin(1001, &msg));
    assert(gate.AllowReconnect(1001, &msg));

    // 开启维护：普通玩家登录与重连均被拒，返回维护公告
    gate.SetMaintenance(true, "scheduled upgrade 03:00-04:00", 1800003600, false);
    assert(gate.IsEnabled());
    assert(!gate.AllowLogin(1001, &msg));
    assert(msg == "scheduled upgrade 03:00-04:00");
    assert(!gate.AllowReconnect(1001, &msg));

    // 加入白名单后放行，移出后再次拦截
    gate.AddWhitelistPlayer(9001);
    assert(gate.AllowLogin(9001, &msg));
    assert(gate.AllowReconnect(9001, &msg));
    assert(!gate.AllowLogin(9002, &msg));

    gate.RemoveWhitelistPlayer(9001);
    assert(!gate.AllowLogin(9001, &msg));

    // 软维护模式：拦截新登录，但允许已有会话重连
    gate.SetMaintenance(true, "soft drain", 0, /*allow_reconnect=*/true);
    assert(!gate.AllowLogin(1001, &msg));
    assert(gate.AllowReconnect(1001, &msg));

    const auto snap = gate.Snapshot();
    assert(snap.enabled);
    assert(snap.allow_reconnect);
    assert(snap.notice == "soft drain");

    // PublicError 判定 ERR_MAINTENANCE 可重试
    assert(gameproto::ErrorCodeRetryable(gameproto::kErrMaintenance));

    gate.ResetForTest();
    assert(gate.AllowLogin(1001, &msg));
    std::cout << "PASS: MaintenanceGate\n";
}

void TestGmAuditLog() {
    char tmpl[] = "/tmp/lunaserver_gm_audit_XXXXXX";
    const int fd = ::mkstemp(tmpl);
    assert(fd >= 0);
    ::close(fd);
    const std::string path(tmpl);

    auto &audit = GmAuditLog::Instance();
    audit.ClearMemoryForTest();
    audit.SetAuditFilePath(path);

    GmAuditEntry e1;
    e1.actor = "ops-alice";
    e1.source_ip = "127.0.0.1";
    e1.action = "admin.maintenance.update";
    e1.target = "cluster";
    e1.detail_json = "{\"enabled\":true}";
    e1.ok = true;
    e1.trace_id = "tr-1";
    audit.Record(e1);

    GmAuditEntry e2;
    e2.actor = "gm-bob";
    e2.source_ip = "10.0.0.5";
    e2.action = "gm.mail.deliver";
    e2.target = "player:42";
    e2.detail_json = "{\"mail_id\":99}";
    e2.ok = false;
    e2.error_code = "INVALID_ARGUMENT";
    e2.trace_id = "tr-2";
    audit.Record(e2);

    // 内存环形缓冲应按时间倒序返回（最新在前）
    const auto rec = audit.Recent(10);
    assert(rec.size() == 2);
    assert(rec[0].action == "gm.mail.deliver");
    assert(rec[0].actor == "gm-bob");
    assert(!rec[0].ok);
    assert(rec[0].error_code == "INVALID_ARGUMENT");
    assert(rec[1].action == "admin.maintenance.update");
    assert(rec[1].ok);
    assert(rec[1].ts_unix_ms > 0);

    // JSONL 文件落盘可被逐行反序列化
    std::ifstream in(path);
    assert(in.good());
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty())
            lines.push_back(line);
    }
    assert(lines.size() == 2);

    Json::CharReaderBuilder rb;
    std::unique_ptr<Json::CharReader> reader(rb.newCharReader());
    Json::Value parsed;
    std::string errs;
    assert(reader->parse(lines[1].data(), lines[1].data() + lines[1].size(), &parsed, &errs));
    assert(parsed["action"].asString() == "gm.mail.deliver");
    assert(parsed["target"].asString() == "player:42");
    assert(parsed["ok"].asBool() == false);

    audit.SetAuditFilePath("");
    audit.ClearMemoryForTest();
    ::unlink(path.c_str());
    std::cout << "PASS: GmAuditLog\n";
}

}  // namespace

int main() {
    ConnectionPool::ForbidInit("maintenance_gm_audit_test unit isolation");
    // 在进程内验证错误响应，不连接管理端口。
    HttpRequest request;
    request.SetMethod("POST");
    request.SetUrl("/api/gm/mail/deliver");
    HttpResponse response(false);
    HttpResponseCallback(request, &response);
    const std::string wire = response.message();
    const auto split = wire.find("\r\n\r\n");
    Json::Value error;
    Json::Reader reader;
    if (wire.find("HTTP/1.1 403 ") != 0 || split == std::string::npos ||
        !reader.parse(wire.substr(split + 4), error) || !error["ok"].isBool() ||
        error["ok"].asBool() || error["error_code"].asString() != "PERMISSION_DENIED" ||
        error["message"].asString() != "gm_session_invalid")
        return 1;
    // 验证拆分后的只读分支仍能命中，不连接数据库或正式管理端口。
    for (const char *path : {"/api/admin/maintenance", "/api/admin/drain", "/api/version"}) {
        HttpRequest get;
        get.SetMethod("GET");
        get.SetUrl(path);
        HttpResponse reply(false);
        HttpResponseCallback(get, &reply);
        const std::string data = reply.message();
        const auto pos = data.find("\r\n\r\n");
        Json::Value json;
        if (data.find("HTTP/1.1 200 ") != 0 || pos == std::string::npos ||
            !reader.parse(data.substr(pos + 4), json) || !json.isObject()) {
            std::cerr << "unexpected response for " << path << std::endl;
            return 1;
        }
    }
    TestMaintenanceGate();
    TestGmAuditLog();
    std::cout << "maintenance_gm_audit_test PASS\n";
    return 0;
}
