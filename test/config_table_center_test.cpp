/**
 * @file config_table_center_test.cpp
 * @brief ConfigTableCenter 初始加载、战斗四表校验、跨表引用校验、双缓冲原子热更与并发读取单测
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

void TestLoadRepoTablesAndCombatSchemas() {
    auto &center = ConfigTableCenter::Instance();
    center.ResetForTest();

    std::string err;
    assert(center.LoadFromDir("config/tables", &err));
    auto snap = center.Current();
    assert(snap->version == 1);
    assert(snap->items.size() >= 5);
    assert(snap->skills.size() >= 6);
    assert(snap->buffs.size() >= 3);
    assert(snap->monsters.size() >= 3);
    assert(snap->spawns.size() >= 4);
    assert(snap->bundle_sha256.size() == 64);

    assert(snap->FindItem(1001) != nullptr);
    const auto *slash = snap->FindSkill(101);
    assert(slash != nullptr);
    assert(slash->damage_type == "PHYSICAL");
    assert(slash->target_type == "SECTOR");
    assert(slash->base_damage == 8);
    assert(slash->cooldown_ms == 800);

    const auto *whirl = snap->FindSkill(103);
    assert(whirl != nullptr);
    assert(whirl->target_type == "SELF_AOE");
    assert(whirl->buff_id == 1001);

    const auto *thunder = snap->FindSkill(105);
    assert(thunder != nullptr);
    assert(thunder->target_type == "SELF_AOE");
    assert(thunder->buff_id == 1001);
    assert(thunder->base_damage > 0);

    const auto *soul = snap->FindSkill(106);
    assert(soul != nullptr);
    assert(soul->target_type == "CIRCLE");
    assert(soul->buff_id == 1002);
    assert(soul->base_damage > 0);

    const auto *radiant = snap->FindSkill(107);
    assert(radiant != nullptr);
    assert(radiant->target_type == "CIRCLE");
    assert(radiant->buff_id == 1003);
    assert(radiant->base_damage > 0);

    const auto *frost = snap->FindBuff(1001);
    assert(frost != nullptr);
    assert(frost->kind == "MOVE_SPEED_MOD");
    assert(frost->duration_ms == 3000);

    const auto *boss = snap->FindMonster(2001);
    assert(boss != nullptr);
    assert(boss->is_boss);
    assert(boss->max_hp == 2600);
    assert(boss->special_skill_id == 2001);
    assert(boss->respawn_sec == 0);
    assert(boss->loot.size() == 2);

    const auto *elite_slime = snap->FindMonster(1101);
    assert(elite_slime != nullptr);
    assert(elite_slime->max_hp >= 200);
    const auto *elite_mage = snap->FindMonster(1102);
    assert(elite_mage != nullptr);
    assert(elite_mage->max_hp >= 180);

    const auto spawns_1002 = snap->SpawnsForMap(1002);
    const auto spawns_2102 = snap->SpawnsForMap(2102);
    assert(spawns_1002.size() >= 38);
    assert(spawns_2102.size() == 2);

    const auto st = center.Status();
    assert(st.buff_count == snap->buffs.size());
    assert(st.monster_count == snap->monsters.size());
    assert(st.spawn_count == snap->spawns.size());
    std::cout << "PASS: repo config/tables including combat schemas\n";
}

void TestLoadReloadAndRollback() {
    auto &center = ConfigTableCenter::Instance();
    const std::string dir = MakeTempDir();
    WriteFile(dir + "/items.json",
              R"({"items":[{"item_id":10,"name":"Herb","category":"consumable","max_stack":50,"sell_price":5}]})");
    WriteFile(dir + "/skills.json",
              R"({"skills":[{"skill_id":1,"name":"Strike","cooldown_ms":500,"range":2.5,"mp_cost":0,"damage":20,"buff_id":50}]})");
    WriteFile(dir + "/buffs.json",
              R"({"buffs":[{"buff_id":50,"name":"Slow","kind":"MOVE_SPEED_MOD","duration_ms":2000,"value":-0.25}]})");
    WriteFile(dir + "/monsters.json",
              R"({"monsters":[{"template_id":500,"name":"Slime","max_hp":80,"attack":10,"move_speed":4.5,"aggro_radius":6.0,"leash_radius":16.0,"attack_range":2.0,"attack_cooldown_ms":1500,"basic_skill_id":1,"respawn_sec":10,"loot":[{"item_id":10,"min_count":1,"max_count":2,"drop_chance":1.0}]}]})");
    WriteFile(dir + "/spawns.json",
              R"({"spawns":[{"spawn_id":9001,"map_template_id":1002,"monster_template_id":500,"x":10.0,"y":0.0,"z":20.0,"count":2,"patrol_radius":3.0,"scatter_radius":1.5}]})");
    WriteFile(dir + "/server_tuning.json",
              R"({"max_bag_soft_cap":1000,"chat_cooldown_ms":500,"max_mail_attachments":5})");

    center.ResetForTest();
    std::string err;
    assert(center.LoadFromDir(dir, &err));
    const auto v1 = center.Current();
    assert(v1->version == 1);
    assert(v1->FindItem(10)->max_stack == 50);
    assert(v1->FindMonster(500)->max_hp == 80);
    assert(v1->tuning.chat_cooldown_ms == 500);

    // 并发读线程在热更期间不崩不读到半截数据
    std::atomic<bool> stop{false};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            auto s = center.Current();
            const auto *it = s->FindItem(10);
            assert(it != nullptr);
            assert(it->max_stack == 50 || it->max_stack == 99);
            const auto *m = s->FindMonster(500);
            assert(m != nullptr);
            assert(m->max_hp == 80 || m->max_hp == 120);
        }
    });

    // 热更生效：版本升至 2，hash 变化
    WriteFile(dir + "/items.json",
              R"({"items":[{"item_id":10,"name":"Herb","category":"consumable","max_stack":99,"sell_price":8}]})");
    WriteFile(dir + "/monsters.json",
              R"({"monsters":[{"template_id":500,"name":"Slime","max_hp":120,"attack":12,"move_speed":4.5,"aggro_radius":6.0,"leash_radius":16.0,"attack_range":2.0,"attack_cooldown_ms":1500,"basic_skill_id":1,"respawn_sec":10,"loot":[{"item_id":10,"min_count":1,"max_count":2,"drop_chance":1.0}]}]})");
    assert(center.Reload(&err));
    const auto v2 = center.Current();
    assert(v2->version == 2);
    assert(v2->FindItem(10)->max_stack == 99);
    assert(v2->FindMonster(500)->max_hp == 120);
    assert(v2->bundle_sha256 != v1->bundle_sha256);

    // 跨表引用非法：spawns 引用不存在的怪物模板 → 拒绝热更并保留 v2
    WriteFile(dir + "/spawns.json",
              R"({"spawns":[{"spawn_id":9001,"map_template_id":1002,"monster_template_id":99999,"x":10.0,"y":0.0,"z":20.0,"count":2}]})");
    assert(!center.Reload(&err));
    assert(err.find("unknown monster_template_id") != std::string::npos);
    assert(center.Current()->version == 2);

    // 恢复合法 spawns.json，测试重复 ID 回滚
    WriteFile(dir + "/spawns.json",
              R"({"spawns":[{"spawn_id":9001,"map_template_id":1002,"monster_template_id":500,"x":10.0,"y":0.0,"z":20.0,"count":2}]})");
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
    assert(st.reload_fail_count == 3);
    assert(!st.last_error.empty());

    stop.store(true, std::memory_order_relaxed);
    reader.join();

    ::unlink((dir + "/items.json").c_str());
    ::unlink((dir + "/skills.json").c_str());
    ::unlink((dir + "/buffs.json").c_str());
    ::unlink((dir + "/monsters.json").c_str());
    ::unlink((dir + "/spawns.json").c_str());
    ::unlink((dir + "/server_tuning.json").c_str());
    ::rmdir(dir.c_str());
    center.ResetForTest();
    std::cout << "PASS: load, atomic hot-reload, cross-ref validation, rollback, concurrent read\n";
}

}  // namespace

int main() {
    TestLoadRepoTablesAndCombatSchemas();
    TestLoadReloadAndRollback();
    std::cout << "config_table_center_test PASS\n";
    return 0;
}
