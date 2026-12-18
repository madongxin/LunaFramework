/**
 * @file combat_skill_flow_test.cpp
 * @brief M2 端到端战斗单测：进图刷怪快照、技能权威结算、Buff、击杀掉落、尸体清理/重生与死亡复活拦截
 */

#include "CombatWorld.h"
#include "CombatPushBatch.h"
#include "ConfigTableCenter.h"
#include "ConnectionPool.h"
#include "GameLogic.h"
#include "MapCatalog.h"
#include "MapRuntime.h"

#include <cassert>
#include <cmath>
#include <iostream>
#include <string>
#include <vector>

namespace {

void TestCombatEndToEndFlow() {
    std::string err;
    ConfigTableCenter::Instance().ResetForTest();
    assert(ConfigTableCenter::Instance().LoadFromDir("config/tables", &err));
    assert(MapCatalog::Instance().EnsureDefault(&err));

    MapRuntime::Instance().ClearForTest();
    combat::CombatWorld::Instance().ResetForTest();
    combat::CombatWorld::Instance().SetDeterministicSeedForTest(42);

    const uint64_t pid = 991001;
    std::vector<game::GameResponse> observed;
    GameLogic::Instance().SetCombatPushObserverForTest(
        [&](uint64_t target_pid, const game::GameResponse &msg) {
            if (target_pid == pid)
                observed.push_back(msg);
        });

    // 1) 玩家进入 1002 地图：EnterMapRsp.aoi_snapshot 自动包含 5 只存活怪物
    game::GameRequest enter_req;
    enter_req.set_seq(1);
    auto *em = enter_req.mutable_enter_map();
    em->set_player_id(pid);
    em->set_realm_id(1);
    em->set_map_template_id(1002);
    game::GameResponse enter_rsp;
    assert(GameLogic::Instance().Handle(enter_req, &enter_rsp));
    assert(enter_rsp.ok());
    const uint64_t mid = enter_rsp.enter_map().map_instance_id();
    assert(mid != 0);

    int monster_count = 0;
    int elite_count = 0;
    for (const auto &ent : enter_rsp.enter_map().aoi_snapshot()) {
        if (ent.entity_type() == static_cast<uint32_t>(combat::EntityKind::Monster)) {
            ++monster_count;
            assert(combat::IsMonsterEntityId(ent.player_id()));
            assert(ent.template_id() == 1001 || ent.template_id() == 1002 ||
                   ent.template_id() == 1101 || ent.template_id() == 1102);
            if (ent.template_id() == 1101 || ent.template_id() == 1102)
                ++elite_count;
            assert(ent.hp() > 0 && ent.hp() == ent.max_hp());
            assert(ent.life_state() == "ALIVE");
        }
    }
    assert(monster_count >= 7);
    assert(elite_count >= 2);
    std::cout << "PASS: EnterMap auto-spawns " << monster_count << " monsters (" << elite_count
              << " elites) into aoi_snapshot\n";

    // 2) 在玩家正前方 2 米处放置 1 只测试史莱姆（确保在 101 扇形与 103 旋风范围内）
    const auto &self_pos = enter_rsp.enter_map().self().position();
    const auto cfg = ConfigTableCenter::Instance().Current();
    const auto *slime_tpl = cfg->FindMonster(1001);
    assert(slime_tpl != nullptr);
    MonsterTableRow weak_slime = *slime_tpl;
    weak_slime.max_hp = 50;  // 便于 2~3 次技能击杀
    const uint64_t test_mid = combat::CombatWorld::Instance().SpawnMonsterForTest(
        mid, weak_slime, self_pos.x(), self_pos.y(), self_pos.z() + 2.0f);

    // 3) 施放 101 顺劈斩（yaw=0 朝向 +Z）→ 命中扣血、推送 SkillCast + Damage、触发 800ms CD
    const uint32_t coins_before = GameLogic::Instance().GetItemCount(pid, 1001);
    observed.clear();
    game::GameRequest cast1;
    cast1.set_seq(2);
    auto *sk1 = cast1.mutable_release_skill();
    sk1->set_player_id(pid);
    sk1->set_skill_id(101);
    sk1->set_target_entity_id(test_mid);
    sk1->set_cast_yaw(0.0f);
    sk1->set_map_instance_id(mid);
    game::GameResponse rsp1;
    assert(GameLogic::Instance().Handle(cast1, &rsp1));
    assert(rsp1.ok() && rsp1.release_skill().ok());
    assert(rsp1.release_skill().cooldown_ms() == 800);

    bool saw_cast = false;
    bool saw_dmg = false;
    int32_t hp_after_slash = 50;
    for (const auto &p : observed) {
        if (p.has_combat_skill_cast() && p.combat_skill_cast().skill_id() == 101)
            saw_cast = true;
        if (p.has_combat_damage() && p.combat_damage().target_id() == test_mid) {
            saw_dmg = true;
            assert(p.combat_damage().damage() > 0);
            hp_after_slash = p.combat_damage().target_hp();
            assert(hp_after_slash < 50);
        }
    }
    assert(saw_cast && saw_dmg);

    // 冷却期内再次施放 101 → 拒绝 ERR_SKILL_COOLDOWN
    game::GameResponse rsp1_cd;
    cast1.set_seq(3);
    assert(!GameLogic::Instance().Handle(cast1, &rsp1_cd));
    assert(!rsp1_cd.ok());
    assert(rsp1_cd.release_skill().error_code() == "ERR_SKILL_COOLDOWN");
    assert(rsp1_cd.release_skill().cooldown_ms() > 0);
    std::cout << "PASS: 101 Slash authoritative hit, push & cooldown\n";

    // 4) 施放 103 旋风震击 → 扣 20 MP，命中并附加 Buff 1001（冰霜减速）
    observed.clear();
    game::GameRequest cast3;
    cast3.set_seq(4);
    auto *sk3 = cast3.mutable_release_skill();
    sk3->set_player_id(pid);
    sk3->set_skill_id(103);
    sk3->set_map_instance_id(mid);
    game::GameResponse rsp3;
    assert(GameLogic::Instance().Handle(cast3, &rsp3));
    assert(rsp3.ok());
    assert(rsp3.release_skill().remain_mp() == 80);

    bool saw_buff = false;
    bool killed_already = false;
    for (const auto &p : observed) {
        if (p.has_combat_buff() && p.combat_buff().target_id() == test_mid &&
            p.combat_buff().buff_id() == 1001 && p.combat_buff().active()) {
            saw_buff = true;
        }
        if (p.has_combat_damage() && p.combat_damage().target_id() == test_mid &&
            p.combat_damage().target_killed()) {
            killed_already = true;
        }
    }
    if (!killed_already)
        assert(saw_buff);
    std::cout << "PASS: 103 Whirlwind MP deduction & FrostSlow buff\n";

    // 5) 若尚未击杀，补一发 102 火球术完成击杀 → 推送 CombatLootPush 且背包金币增长
    if (!killed_already) {
        observed.clear();
        game::GameRequest cast2;
        cast2.set_seq(5);
        auto *sk2 = cast2.mutable_release_skill();
        sk2->set_player_id(pid);
        sk2->set_skill_id(102);
        sk2->set_target_entity_id(test_mid);
        sk2->set_map_instance_id(mid);
        game::GameResponse rsp2;
        assert(GameLogic::Instance().Handle(cast2, &rsp2));
        assert(rsp2.ok());
        assert(rsp2.release_skill().remain_mp() == 65);
    }

    bool saw_kill = killed_already;
    bool saw_loot = false;
    for (const auto &p : observed) {
        if (p.has_combat_damage() && p.combat_damage().target_id() == test_mid &&
            p.combat_damage().target_killed()) {
            saw_kill = true;
        }
        if (p.has_combat_loot() && p.combat_loot().monster_id() == test_mid &&
            p.combat_loot().player_id() == pid && p.combat_loot().items_size() >= 1) {
            saw_loot = true;
        }
    }
    assert(saw_kill);
    assert(saw_loot);
    assert(GameLogic::Instance().GetItemCount(pid, 1001) > coins_before);
    std::cout << "PASS: Monster kill -> CombatLootPush & inventory grant\n";

    // 6) 推进 CombatWorld::Tick：2 秒后发尸体 LEAVE，15 秒后野外重生发 ENTER
    std::vector<combat::CombatTickOutput> ticks;
    const int64_t far_future_corpse = 1LL << 50;
    combat::CombatWorld::Instance().Tick(far_future_corpse, cfg, &ticks);
    bool saw_leave = false;
    bool saw_respawn = false;
    for (const auto &t : ticks) {
        for (const auto &aev : t.monster_aoi) {
            if (aev.snapshot.monster_id == test_mid && aev.op == 3)
                saw_leave = true;
            if (aev.snapshot.monster_id == test_mid && aev.op == 1 &&
                aev.snapshot.hp == aev.snapshot.max_hp)
                saw_respawn = true;
        }
    }
    assert(saw_leave && saw_respawn);
    std::cout << "PASS: Corpse AOI LEAVE & outdoor monster respawn ENTER\n";

    // 7) 死亡状态禁止施法与移动；Respawn 后恢复 ALIVE 且满血满蓝
    GameLogic::Instance().SetLifeStateForTest(pid, 0, "DEAD");
    game::GameRequest dead_cast;
    dead_cast.set_seq(6);
    dead_cast.mutable_release_skill()->set_player_id(pid);
    dead_cast.mutable_release_skill()->set_skill_id(101);
    game::GameResponse dead_rsp;
    assert(!GameLogic::Instance().Handle(dead_cast, &dead_rsp));
    assert(dead_rsp.release_skill().error_code() == "ERR_PLAYER_DEAD");

    game::RespawnReq rreq;
    rreq.set_player_id(pid);
    rreq.set_map_instance_id(mid);
    rreq.set_operation_id("respawn-combat-test-1");
    game::GameResponse rrsp;
    rrsp.set_seq(7);
    assert(GameLogic::Instance().HandleRespawnForTest(rreq, &rrsp));
    assert(rrsp.ok() && rrsp.respawn().life_state() == "ALIVE");

    game::PlayerAttributes after_respawn;
    assert(GameLogic::Instance().GetPlayerAttributes(pid, &after_respawn));
    assert(after_respawn.hp() == after_respawn.max_hp());
    assert(after_respawn.mp() == after_respawn.max_mp());
    std::cout << "PASS: Dead cast block & Respawn full HP/MP recovery\n";

    // 8) 验证 105/106/107 技能均具备真实范围伤害，且 107 圣盾 Buff 1003 加在玩家自身而非怪物
    MonsterTableRow pack_slime = *slime_tpl;
    pack_slime.max_hp = 500;
    const uint64_t aoe_m1 = combat::CombatWorld::Instance().SpawnMonsterForTest(
        mid, pack_slime, self_pos.x() + 2.0f, self_pos.y(), self_pos.z() + 2.0f);
    const uint64_t aoe_m2 = combat::CombatWorld::Instance().SpawnMonsterForTest(
        mid, pack_slime, self_pos.x() - 2.0f, self_pos.y(), self_pos.z() + 2.0f);

    for (uint32_t sid : {105u, 106u, 107u}) {
        observed.clear();
        game::GameRequest creq;
        creq.set_seq(sid);
        auto *sk = creq.mutable_release_skill();
        sk->set_player_id(pid);
        sk->set_skill_id(sid);
        sk->set_target_x(self_pos.x());
        sk->set_target_z(self_pos.z() + 2.0f);
        sk->set_map_instance_id(mid);
        game::GameResponse crsp;
        assert(GameLogic::Instance().Handle(creq, &crsp));
        assert(crsp.ok() && crsp.release_skill().ok());

        bool hit1 = false;
        bool hit2 = false;
        bool self_shield = false;
        bool monster_shield = false;
        for (const auto &p : observed) {
            if (p.has_combat_damage()) {
                if (p.combat_damage().target_id() == aoe_m1 && p.combat_damage().damage() > 0)
                    hit1 = true;
                if (p.combat_damage().target_id() == aoe_m2 && p.combat_damage().damage() > 0)
                    hit2 = true;
            }
            if (p.has_combat_buff() && p.combat_buff().buff_id() == 1003 &&
                p.combat_buff().active()) {
                if (p.combat_buff().target_id() == pid && p.combat_buff().target_type() == 0)
                    self_shield = true;
                if (p.combat_buff().target_type() == 1)
                    monster_shield = true;
            }
        }
        assert(hit1 && hit2);
        if (sid == 107u) {
            assert(self_shield && !monster_shield);
        }
    }
    std::cout << "PASS: 105/106/107 AoE multi-target damage & 107 HolyShield self-buff\n";

    GameLogic::Instance().SetCombatPushObserverForTest(nullptr);
    combat::CombatWorld::Instance().ResetForTest();
    MapRuntime::Instance().ClearForTest();
    ConfigTableCenter::Instance().ResetForTest();
}

}  // namespace

// 同一次战斗输出，按真实分组键计算所需的 Gateway 请求数，不发网络包。
void TestCombatAggregationReplay() {
    using Batch = gamelogic_internal::CombatPushBatch;
    std::vector<std::string> baseline;
    for (bool enabled : {false, true}) {
        unsigned calls = 0;
        std::vector<std::string> stream;
        Batch batch(enabled, [&](Batch::Items items) {
            bool first = false, second = false;
            for (const auto &item : items) {
                first |= item.gateway_instance_id == "gw1";
                second |= item.gateway_instance_id == "gw2";
                if (item.reliable)
                    assert(items.size() == 2 && items.front().reliable && items.back().reliable);
                stream.push_back(item.gateway_instance_id + item.payload);
            }
            calls += first + second;
        });
        for (int i = 0; i < 9; ++i) {
            Batch::Items items(2);
            items[0].gateway_instance_id = "gw1";
            items[1].gateway_instance_id = "gw2";
            for (auto &item : items) {
                item.payload = std::to_string(i);
                item.reliable = i == 4;
            }
            batch.Append(std::move(items));
        }
        batch.Flush();
        if (enabled)
            assert(stream == baseline && calls == 6);
        else {
            baseline = stream;
            assert(stream.size() == 18 && calls == 18);
        }
        std::cout << "combat replay enabled=" << enabled << " gateway_groups=" << calls << '\n';
    }
}

void TestCombatBatch() {
    using Batch = gamelogic_internal::CombatPushBatch;
    std::vector<Batch::Items> sent;
    auto sink = [&](Batch::Items items) { sent.push_back(std::move(items)); };
    GameLogicPush::GatewayPushItem a, b, kill;
    a.gateway_instance_id = "gw1";
    b.gateway_instance_id = "gw2";
    kill.reliable = true;
    Batch off(false, sink);
    off.Append({a});
    off.Append({b});
    assert(sent.size() == 2);
    sent.clear();
    Batch on(true, sink);
    on.Append({a});
    on.Append({b, a});
    assert(sent.empty());
    on.Append({kill});
    assert(sent.size() == 2 && sent[1][0].reliable);
    assert(sent[0].size() == 3 && sent[0][0].gateway_instance_id == "gw1" &&
           sent[0][1].gateway_instance_id == "gw2" && sent[0][2].gateway_instance_id == "gw1");
    on.Append(Batch::Items(63, a));
    on.Append({b, b});
    on.Flush();
    assert(sent.size() == 4 && sent[2].size() == 63 && sent[3].size() == 2);
    a.payload.resize(40000);
    on.Append({a});
    on.Append({a});
    on.Flush();
    assert(sent.size() == 6);
}

int main() {
    TestCombatBatch();
    TestCombatAggregationReplay();
    ConnectionPool::ForbidInit("combat_skill_flow_test unit isolation");
    TestCombatEndToEndFlow();
    std::cout << "combat_skill_flow_test PASS\n";
    return 0;
}
