/**
 * @file config_table_center_test.cpp
 * @brief ConfigTableCenter 初始加载、双缓冲原子热更、非法配置回滚与并发读取单测
 */

#include "ConfigTableCenter.h"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

std::string MakeTempDir() {
    char tmpl[] = "/tmp/lunaserver_cfg_test_XXXXXX";
    char *d = ::mkdtemp(tmpl);
    assert(d != nullptr);
    return std::string(d);
}

void WriteFile(const std::string &path, const std::string &content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    assert(out.good());
    out << content;
}

void TestLoadReloadAndRollback() {
    auto &center = ConfigTableCenter::Instance();
    center.ResetForTest();

    // 1) 验证仓库内置 config/tables 可直接通过校验
    std::string err;
    assert(center.LoadFromDir("config/tables", &err));
    {
        auto snap = center.Current();
        assert(snap->version == 1);
        assert(snap->items.size() >= 5);
        assert(snap->skills.size() >= 3);
        assert(snap->FindItem(1001) != nullptr);
        assert(snap->FindSkill(101) != nullptr);
        assert(snap->bundle_sha256.size() == 64);
    }

    // 2) 临时目录测试热更与失败自动保留旧版本
    const std::string dir = MakeTempDir();
    WriteFile(dir + "/items.json",
              R"({"items":[{"item_id":10,"name":"Herb","category":"consumable","max_stack":50,"sell_price":5}]})");
    WriteFile(dir + "/skills.json",
              R"({"skills":[{"skill_id":1,"name":"Strike","cooldown_ms":500,"range":2.5,"mp_cost":0,"damage":20}]})");
    WriteFile(dir + "/server_tuning.json",
              R"({"max_bag_soft_cap":1000,"chat_cooldown_ms":500,"max_mail_attachments":5})");

    center.ResetForTest();
    assert(center.LoadFromDir(dir, &err));
    const auto v1 = center.Current();
    assert(v1->version == 1);
    assert(v1->FindItem(10)->max_stack == 50);
    assert(v1->tuning.chat_cooldown_ms == 500);

    // 并发读线程在热更期间不崩不读到半截数据
    std::atomic<bool> stop{false};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            auto s = center.Current();
            const auto *it = s->FindItem(10);
            assert(it != nullptr);
            assert(it->max_stack == 50 || it->max_stack == 99);
        }
    });

    // 热更生效：版本升至 2，hash 变化
    WriteFile(dir + "/items.json",
              R"({"items":[{"item_id":10,"name":"Herb","category":"consumable","max_stack":99,"sell_price":8}]})");
    assert(center.Reload(&err));
    const auto v2 = center.Current();
    assert(v2->version == 2);
    assert(v2->FindItem(10)->max_stack == 99);
    assert(v2->bundle_sha256 != v1->bundle_sha256);

    // 写入非法重复 ID → 热更失败并保留 v2 完整快照
    WriteFile(dir + "/items.json",
              R"({"items":[{"item_id":10,"name":"A","max_stack":1},{"item_id":10,"name":"B","max_stack":1}]})");
    assert(!center.Reload(&err));
    assert(err.find("duplicate") != std::string::npos);
    assert(center.Current()->version == 2);
    assert(center.Current()->FindItem(10)->max_stack == 99);

    // 写入非法 JSON → 热更失败并保留 v2
    WriteFile(dir + "/skills.json", "{broken json");
    assert(!center.Reload(&err));
    assert(center.Current()->version == 2);

    const auto st = center.Status();
    assert(st.version == 2);
    assert(st.reload_ok_count == 2);
    assert(st.reload_fail_count == 2);
    assert(!st.last_error.empty());

    stop.store(true, std::memory_order_relaxed);
    reader.join();

    ::unlink((dir + "/items.json").c_str());
    ::unlink((dir + "/skills.json").c_str());
    ::unlink((dir + "/server_tuning.json").c_str());
    ::rmdir(dir.c_str());
    center.ResetForTest();
    std::cout << "PASS: load, atomic hot-reload, rollback, concurrent read\n";
}

}  // namespace

int main() {
    TestLoadReloadAndRollback();
    std::cout << "config_table_center_test PASS\n";
    return 0;
}
