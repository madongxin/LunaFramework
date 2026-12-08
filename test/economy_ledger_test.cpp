/**
 * @file economy_ledger_test.cpp
 * @brief EconomyLedger 产消流水记录、按玩家过滤、TraceID 自动继承与 JSONL 落盘单测
 */

#include "ConnectionPool.h"
#include "EconomyLedger.h"
#include "Logging.h"

#include <cassert>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <json/json.h>
#include <string>
#include <unistd.h>
#include <vector>

int main() {
    ConnectionPool::ForbidInit("economy_ledger_test unit isolation");

    char tmpl[] = "/tmp/lunaserver_econ_test_XXXXXX";
    const int fd = ::mkstemp(tmpl);
    assert(fd >= 0);
    ::close(fd);
    const std::string path(tmpl);

    auto &ledger = EconomyLedger::Instance();
    ledger.ClearMemoryForTest();
    ledger.SetLedgerFilePath(path);

    {
        ScopedLogTrace tr("gw-econ-1", 1001);
        EconomyLedgerEntry e1;
        e1.player_id = 1001;
        e1.asset_id = 2001;
        e1.delta = 10;
        e1.balance_before = 5;
        e1.balance_after = 15;
        e1.asset_version = 2;
        e1.source = "GRANT";
        e1.idempotency_key = "idem-1";
        ledger.RecordLocal(e1);
    }
    {
        ScopedLogTrace tr("gw-econ-2", 1002);
        EconomyLedgerEntry e2;
        e2.player_id = 1002;
        e2.asset_id = 1001;
        e2.delta = -50;
        e2.balance_before = 200;
        e2.balance_after = 150;
        e2.asset_version = 9;
        e2.source = "CONSUME";
        e2.idempotency_key = "idem-2";
        ledger.RecordLocal(e2);
    }

    const auto all = ledger.Recent(10);
    assert(all.size() == 2);
    assert(all[0].player_id == 1002 && all[0].delta == -50 && all[0].trace_id == "gw-econ-2");
    assert(all[1].player_id == 1001 && all[1].delta == 10 && all[1].trace_id == "gw-econ-1");

    const auto p1 = ledger.RecentForPlayer(1001, 10);
    assert(p1.size() == 1);
    assert(p1[0].balance_before == 5 && p1[0].balance_after == 15);
    assert(p1[0].source == "GRANT");

    // 校验 JSONL 文件内容完整可解析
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
    Json::Value doc;
    std::string errs;
    assert(reader->parse(lines[1].data(), lines[1].data() + lines[1].size(), &doc, &errs));
    assert(doc["player_id"].asUInt64() == 1002);
    assert(doc["delta"].asInt64() == -50);
    assert(doc["balance_before"].asUInt64() == 200);
    assert(doc["balance_after"].asUInt64() == 150);
    assert(doc["trace_id"].asString() == "gw-econ-2");

    ledger.SetLedgerFilePath("");
    ledger.ClearMemoryForTest();
    ::unlink(path.c_str());
    std::cout << "economy_ledger_test PASS\n";
    return 0;
}
