/**
 * @file ops_polish_test.cpp
 * @brief 验证 BuildInfo 隔离、AsyncLogging Formal 禁 stderr、以及 HandleReleaseSkill 实时读取热更配置表
 */

#include "BuildInfo.h"
#include "ConfigTableCenter.h"
#include "ConnectionPool.h"
#include "GameLogic.h"
#include "OpsMetrics.h"
#include "ServerStats.h"
#include <sstream>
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

    auto cast_skill = [](uint64_t player_id, uint32_t skill_id, game::GameResponse *rsp) {
        game::GameRequest greq;
        greq.set_seq(1);
        auto *sk = greq.mutable_release_skill();
        sk->set_player_id(player_id);
        sk->set_skill_id(skill_id);
        return GameLogic::Instance().Handle(greq, rsp);
    };

    game::GameResponse rsp1;
    assert(cast_skill(88001, 101, &rsp1));
    assert(rsp1.ok());
    assert(rsp1.release_skill().cooldown_ms() == 800);

    // 热更新 skills.json：将技能 101 冷却调整为 1234ms，立即生效
    WriteFile(dir + "/skills.json",
              R"({"skills":[{"skill_id":101,"name":"Slash","cooldown_ms":1234,"range":3.0,"mp_cost":0,"damage":35}]})");
    assert(center.Reload(&err));

    game::GameResponse rsp2;
    assert(cast_skill(88002, 101, &rsp2));
    assert(rsp2.ok());
    assert(rsp2.release_skill().cooldown_ms() == 1234);

    // 未在配置表中定义的技能走兼容默认冷却（1500ms）
    game::GameResponse rsp3;
    assert(cast_skill(88003, 9999, &rsp3));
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
    // 固定一个采样值，检查输出格式和三个直方图的相对顺序。
    const auto previous = ServerStats::db_wait_le_1.exchange(17);
    std::ostringstream metrics;
    OpsMetrics::Instance().AppendPrometheusRuntimeMisc(metrics);
    ServerStats::db_wait_le_1.store(previous);
    const auto text = metrics.str();
    const auto db = text.find("lunaserver_db_pool_wait_ms_bucket{le=\"1\"} 17\n");
    const auto redis = text.find("# TYPE lunaserver_redis_acquire_wait_ms histogram\n");
    const auto session = text.find("# TYPE lunaserver_session_acquire_ms histogram\n");
    if (!(db < redis && redis < session && session != std::string::npos))
        return 1;
    TestBuildInfo();
    TestStderrEchoEnvPolicy();
    TestSkillHotReloadCooldown();
    std::cout << "ops_polish_test PASS\n";
    return 0;
}
