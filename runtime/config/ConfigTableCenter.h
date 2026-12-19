#pragma once

/**
 * @file ConfigTableCenter.h
 * @brief 策划配置表只读中心与双缓冲无停服原子热更新
 *
 * 读路径通过 std::atomic_load(shared_ptr<const ConfigTableSnapshot>) 无锁获取不可变快照；
 * 热更新（Reload）在后台构建并完整校验新快照（JSON 语法 + 字段约束 + 重复 ID 检测 + 跨表引用 + SHA-256），
 * 全部通过后原子替换指针；任意表校验失败则保留旧版本，零局部污染。
 */

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

struct HeroTableRow {
    uint32_t hero_id = 0;
    uint32_t profession_id = 1;  // 1=Warrior, 2=Archer
    uint32_t gender = 0;         // 0=Male, 1=Female
    uint32_t skill_set_id = 1;
    std::string name;
};

struct ItemTableRow {
    uint32_t item_id = 0;
    std::string name;
    std::string category;
    uint32_t max_stack = 1;
    uint32_t sell_price = 0;
};

struct SkillTableRow {
    uint32_t skill_id = 0;
    std::string name;
    uint32_t profession_id = 0;             // 0=通用/怪物，1=Warrior，2=Archer
    int32_t cooldown_ms = 0;
    float range = 0.0f;
    int32_t mp_cost = 0;
    int32_t damage = 0;                     // 兼容旧字段；若未填 base_damage 则回退取 damage
    std::string damage_type = "PHYSICAL";   // PHYSICAL | MAGICAL
    std::string target_type = "SECTOR";     // SECTOR | CIRCLE | PROJECTILE | SELF_AOE | SINGLE | LINE | SELF_BUFF
    float radius = 0.0f;
    float angle_deg = 120.0f;
    int32_t target_limit = 0;               // 0=不限；>0 限制单次命中目标数
    int32_t base_damage = 0;
    float power_scale = 1.0f;
    int32_t telegraph_ms = 0;
    float projectile_speed = 0.0f;
    uint32_t buff_id = 0;
};

struct BuffTableRow {
    uint32_t buff_id = 0;
    std::string name;
    std::string kind;                       // MOVE_SPEED_MOD | DOT | SHIELD | STAT_BUFF | STUN
    int32_t duration_ms = 0;
    int32_t tick_interval_ms = 0;
    float value = 0.0f;
    float crit_chance_add = 0.0f;           // STAT_BUFF 暴击率加成（0..1）
    float attack_pct = 0.0f;                // STAT_BUFF 物理攻击倍率加成（如 0.20 = +20%）
    std::string damage_type = "MAGICAL";    // PHYSICAL | MAGICAL（DOT 生效）
};

struct MonsterLootRow {
    uint32_t item_id = 0;
    uint32_t min_count = 1;
    uint32_t max_count = 1;
    float drop_chance = 1.0f;
};

struct MonsterTableRow {
    uint32_t template_id = 0;
    std::string name;
    bool is_boss = false;
    int32_t max_hp = 100;
    int32_t attack = 10;
    int32_t spell_power = 0;
    int32_t defense = 0;
    int32_t magic_resistance = 0;
    float move_speed = 5.0f;
    float aggro_radius = 8.0f;
    float leash_radius = 22.0f;
    float attack_range = 2.4f;
    int32_t attack_cooldown_ms = 1600;
    uint32_t basic_skill_id = 0;
    uint32_t special_skill_id = 0;
    int32_t special_cooldown_ms = 0;
    int32_t respawn_sec = 15;
    int32_t loot_top_n = 1;
    std::vector<MonsterLootRow> loot;
};

struct SpawnPointRow {
    uint32_t spawn_id = 0;
    uint64_t map_template_id = 0;
    uint32_t monster_template_id = 0;
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    uint32_t count = 1;
    float patrol_radius = 4.0f;
    float scatter_radius = 2.0f;
};

struct ServerTuningTable {
    int64_t max_bag_soft_cap = 999999;
    int32_t chat_cooldown_ms = 1000;
    int32_t max_mail_attachments = 8;
    std::string maintenance_default_notice = "server under maintenance";
};

struct ConfigTableSnapshot {
    uint64_t version = 0;
    int64_t loaded_unix_ms = 0;
    std::string tables_dir;
    std::string bundle_sha256;
    std::unordered_map<uint32_t, HeroTableRow> heroes;
    std::unordered_map<uint32_t, ItemTableRow> items;
    std::unordered_map<uint32_t, SkillTableRow> skills;
    std::unordered_map<uint32_t, BuffTableRow> buffs;
    std::unordered_map<uint32_t, MonsterTableRow> monsters;
    std::vector<SpawnPointRow> spawns;
    ServerTuningTable tuning;

    const HeroTableRow *FindHero(uint32_t hero_id) const {
        auto it = heroes.find(hero_id);
        return it == heroes.end() ? nullptr : &it->second;
    }
    const ItemTableRow *FindItem(uint32_t item_id) const {
        auto it = items.find(item_id);
        return it == items.end() ? nullptr : &it->second;
    }
    const SkillTableRow *FindSkill(uint32_t skill_id) const {
        auto it = skills.find(skill_id);
        return it == skills.end() ? nullptr : &it->second;
    }
    const BuffTableRow *FindBuff(uint32_t buff_id) const {
        auto it = buffs.find(buff_id);
        return it == buffs.end() ? nullptr : &it->second;
    }
    const MonsterTableRow *FindMonster(uint32_t template_id) const {
        auto it = monsters.find(template_id);
        return it == monsters.end() ? nullptr : &it->second;
    }
    std::vector<const SpawnPointRow *> SpawnsForMap(uint64_t map_template_id) const {
        std::vector<const SpawnPointRow *> out;
        for (const auto &sp : spawns) {
            if (sp.map_template_id == map_template_id)
                out.push_back(&sp);
        }
        return out;
    }
};

struct ConfigTableStatus {
    uint64_t version = 0;
    int64_t last_reload_unix_ms = 0;
    uint64_t reload_ok_count = 0;
    uint64_t reload_fail_count = 0;
    size_t item_count = 0;
    size_t skill_count = 0;
    size_t buff_count = 0;
    size_t monster_count = 0;
    size_t spawn_count = 0;
    std::string tables_dir;
    std::string bundle_sha256;
    std::string last_error;
};

class ConfigTableCenter {
public:
    static ConfigTableCenter &Instance();

    /** 从指定目录首次加载配置表；失败时保留当前快照并填充 err。 */
    bool LoadFromDir(const std::string &tables_dir, std::string *err = nullptr);

    /** 使用最近一次配置的目录（或默认 config/tables）执行原子热更新。 */
    bool Reload(std::string *err = nullptr);

    /** 无锁读取当前不可变配置快照（始终非空）。 */
    std::shared_ptr<const ConfigTableSnapshot> Current() const;

    /** 管理口/监控查询状态摘要。 */
    ConfigTableStatus Status() const;

    /** 供单元测试重置状态。 */
    void ResetForTest();

private:
    ConfigTableCenter();
    bool LoadAndPublishLocked(const std::string &dir, std::string *err);

    mutable std::mutex reload_mu_;
    std::shared_ptr<const ConfigTableSnapshot> active_;
    std::string tables_dir_;
    uint64_t next_version_ = 1;
    uint64_t reload_ok_count_ = 0;
    uint64_t reload_fail_count_ = 0;
    int64_t last_reload_unix_ms_ = 0;
    std::string last_error_;
};
