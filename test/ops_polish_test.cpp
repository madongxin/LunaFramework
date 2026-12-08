/**
 * @file ops_polish_test.cpp
 * @brief 验证 BuildInfo 隔离、AsyncLogging Formal 禁 stderr、以及 HandleReleaseSkill 实时读取热更配置表
 */

#include "BuildInfo.h"
#include "ConfigTableCenter.h"
#include "ConnectionPool.h"
#include "GameLogic.h"
#include "LogEnvConfig.h"
#include "game.pb.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>

namespace {

void WriteFile(const std::string &path, const std::string &content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    assert(out.good());
    out << content;
}

void TestBuildInfo() {
    assert(LunaBuildGitSha() != nullptr && std::strlen(LunaBuildGitSha()) > 0);
    assert(LunaBuildSchemaSha256() != nullptr && std::strlen(LunaBuildSchemaSha256()) == 64);
    assert(LunaBuildTime() != nullptr && std::strlen(LunaBuildTime()) > 0);
    std::cout << "PASS: BuildInfo\n";
}

void TestStderrEchoEnvPolicy() {
    ::unsetenv("LUNASERVER_LOG_STDERR");
    ::unsetenv("LUNASERVER_FORMAL");
    assert(StderrEchoEnabledFromEnv());

    ::setenv("LUNASERVER_FORMAL", "1", 1);
    assert(!StderrEchoEnabledFromEnv());

    ::setenv("LUNASERVER_LOG_STDERR", "1", 1);
    assert(StderrEchoEnabledFromEnv());

    ::setenv("LUNASERVER_LOG_STDERR", "0", 1);
    ::unsetenv("LUNASERVER_FORMAL");
    assert(!StderrEchoEnabledFromEnv());

    ::unsetenv("LUNASERVER_LOG_STDERR");
    ::unsetenv("LUNASERVER_FORMAL");
    std::cout << "PASS: StderrEchoEnabledFromEnv\n";
}

void TestSkillHotReloadCooldown() {
    char tmpl[] = "/tmp/lunaserver_skill_cfg_XXXXXX";
    char *dir_raw = ::mkdtemp(tmpl);
    assert(dir_raw != nullptr);
    const std::string dir(dir_raw);

    WriteFile(dir + "/items.json",
              R"({"items":[{"item_id":1,"name":"Coin","category":"currency","max_stack":100,"sell_price":1}]})");
    WriteFile(dir + "/skills.json",
              R"({"skills":[{"skill_id":101,"name":"Slash","cooldown_ms":800,"range":3.0,"mp_cost":0,"damage":35}]})");
    WriteFile(dir + "/server_tuning.json", R"({"max_bag_soft_cap":999999})");

    auto &center = ConfigTableCenter::Instance();
    center.ResetForTest();
    std::string err;
    assert(center.LoadFromDir(dir, &err));

    game::ReleaseSkillReq req1;
    req1.set_player_id(88001);
    req1.set_skill_id(101);
    game::GameResponse rsp1;
    assert(GameLogic::Instance().HandleReleaseSkill(req1, &rsp1));
    assert(rsp1.ok());
    assert(rsp1.release_skill().cooldown_ms() == 800);

    // 热更新 skills.json：将技能 101 冷却调整为 1234ms，立即生效
    WriteFile(dir + "/skills.json",
              R"({"skills":[{"skill_id":101,"name":"Slash","cooldown_ms":1234,"range":3.0,"mp_cost":0,"damage":35}]})");
    assert(center.Reload(&err));

    game::ReleaseSkillReq req2;
    req2.set_player_id(88002);
    req2.set_skill_id(101);
    game::GameResponse rsp2;
    assert(GameLogic::Instance().HandleReleaseSkill(req2, &rsp2));
    assert(rsp2.ok());
    assert(rsp2.release_skill().cooldown_ms() == 1234);

    // 未在配置表中定义的技能走兼容默认冷却（1500ms）
    game::ReleaseSkillReq req3;
    req3.set_player_id(88003);
    req3.set_skill_id(9999);
    game::GameResponse rsp3;
    assert(GameLogic::Instance().HandleReleaseSkill(req3, &rsp3));
    assert(rsp3.ok());
    assert(rsp3.release_skill().cooldown_ms() == 1500);

    center.ResetForTest();
    ::unlink((dir + "/items.json").c_str());
    ::unlink((dir + "/skills.json").c_str());
    ::unlink((dir + "/server_tuning.json").c_str());
    ::rmdir(dir.c_str());
    std::cout << "PASS: HandleReleaseSkill ConfigTableCenter hot-reload\n";
}

}  // namespace

int main() {
    ConnectionPool::ForbidInit("ops_polish_test unit isolation");
    TestBuildInfo();
    TestStderrEchoEnvPolicy();
    TestSkillHotReloadCooldown();
    std::cout << "ops_polish_test PASS\n";
    return 0;
}
