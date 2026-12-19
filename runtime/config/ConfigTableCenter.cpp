/**
 * @file ConfigTableCenter.cpp
 * @brief 策划配置表中心：JSON 校验、跨表引用校验、SHA-256 摘要与双缓冲原子热更新实现
 */

#include "ConfigTableCenter.h"

#include "FileHash.h"
#include "Logging.h"

#include <atomic>
#include <chrono>
#include <fstream>
#include <json/json.h>
#include <sstream>
#include <sys/stat.h>
#include <unordered_set>

namespace {

int64_t NowUnixMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

bool FileExists(const std::string &path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0;
}

bool ParseJsonFile(const std::string &path, Json::Value *out, std::string *err) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        if (err)
            *err = "cannot open " + path;
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string body = ss.str();

    Json::CharReaderBuilder rb;
    std::unique_ptr<Json::CharReader> reader(rb.newCharReader());
    std::string parse_err;
    if (!reader->parse(body.data(), body.data() + body.size(), out, &parse_err)) {
        if (err)
            *err = "json parse failed for " + path + ": " + parse_err;
        return false;
    }
    return true;
}

bool IsValidDamageType(const std::string &t) {
    return t == "PHYSICAL" || t == "MAGICAL";
}

bool IsValidSkillTargetType(const std::string &t) {
    return t == "SECTOR" || t == "CIRCLE" || t == "PROJECTILE" || t == "SELF_AOE" ||
           t == "SINGLE" || t == "LINE" || t == "SELF_BUFF";
}

bool IsValidBuffKind(const std::string &k) {
    return k == "MOVE_SPEED_MOD" || k == "DOT" || k == "SHIELD" || k == "STAT_BUFF" ||
           k == "STUN";
}

void PopulateDefaultHeroes(std::unordered_map<uint32_t, HeroTableRow> *out) {
    if (!out)
        return;
    out->clear();
    (*out)[0] = HeroTableRow{0, 1, 0, 1, "Male Warrior"};
    (*out)[1] = HeroTableRow{1, 1, 1, 1, "Female Warrior"};
    (*out)[2] = HeroTableRow{2, 2, 1, 2, "Forest Archer"};
}

bool LoadHeroesTable(const std::string &path, std::unordered_map<uint32_t, HeroTableRow> *out,
                     std::string *err) {
    Json::Value root;
    if (!ParseJsonFile(path, &root, err))
        return false;
    const Json::Value &arr = root.isMember("heroes") ? root["heroes"] : root;
    if (!arr.isArray()) {
        if (err)
            *err = "heroes.json must contain a 'heroes' array";
        return false;
    }
    out->clear();
    for (Json::ArrayIndex i = 0; i < arr.size(); ++i) {
        const auto &j = arr[i];
        if (!j.isObject() || !j.isMember("hero_id")) {
            if (err)
                *err = "heroes.json entry #" + std::to_string(i) + " missing hero_id";
            return false;
        }
        HeroTableRow row;
        row.hero_id = j["hero_id"].asUInt();
        row.profession_id = j.get("profession_id", 1).asUInt();
        row.gender = j.get("gender", 0).asUInt();
        row.skill_set_id = j.get("skill_set_id", row.profession_id).asUInt();
        row.name = j.get("name", "").asString();
        if (row.profession_id == 0 || row.gender > 2 || row.name.empty()) {
            if (err)
                *err = "heroes.json invalid row hero_id=" + std::to_string(row.hero_id);
            return false;
        }
        if (out->count(row.hero_id)) {
            if (err)
                *err = "heroes.json duplicate hero_id=" + std::to_string(row.hero_id);
            return false;
        }
        (*out)[row.hero_id] = std::move(row);
    }
    if (out->empty()) {
        if (err)
            *err = "heroes.json must not be empty";
        return false;
    }
    return true;
}

bool LoadItemsTable(const std::string &path, std::unordered_map<uint32_t, ItemTableRow> *out,
                    std::string *err) {
    Json::Value root;
    if (!ParseJsonFile(path, &root, err))
        return false;
    const Json::Value &arr = root.isMember("items") ? root["items"] : root;
    if (!arr.isArray()) {
        if (err)
            *err = "items.json must contain an 'items' array";
        return false;
    }
    out->clear();
    for (Json::ArrayIndex i = 0; i < arr.size(); ++i) {
        const auto &j = arr[i];
        if (!j.isObject() || !j.isMember("item_id")) {
            if (err)
                *err = "items.json entry #" + std::to_string(i) + " missing item_id";
            return false;
        }
        ItemTableRow row;
        row.item_id = j["item_id"].asUInt();
        row.name = j.get("name", "").asString();
        row.category = j.get("category", "misc").asString();
        row.max_stack = j.get("max_stack", 1).asUInt();
        row.sell_price = j.get("sell_price", 0).asUInt();
        if (row.item_id == 0 || row.name.empty() || row.max_stack == 0) {
            if (err)
                *err = "items.json invalid row item_id=" + std::to_string(row.item_id);
            return false;
        }
        if (out->count(row.item_id)) {
            if (err)
                *err = "items.json duplicate item_id=" + std::to_string(row.item_id);
            return false;
        }
        (*out)[row.item_id] = std::move(row);
    }
    return true;
}

bool LoadSkillsTable(const std::string &path, std::unordered_map<uint32_t, SkillTableRow> *out,
                     std::string *err) {
    Json::Value root;
    if (!ParseJsonFile(path, &root, err))
        return false;
    const Json::Value &arr = root.isMember("skills") ? root["skills"] : root;
    if (!arr.isArray()) {
        if (err)
            *err = "skills.json must contain a 'skills' array";
        return false;
    }
    out->clear();
    for (Json::ArrayIndex i = 0; i < arr.size(); ++i) {
        const auto &j = arr[i];
        if (!j.isObject() || !j.isMember("skill_id")) {
            if (err)
                *err = "skills.json entry #" + std::to_string(i) + " missing skill_id";
            return false;
        }
        SkillTableRow row;
        row.skill_id = j["skill_id"].asUInt();
        row.name = j.get("name", "").asString();
        row.profession_id = j.get("profession_id", 0).asUInt();
        row.cooldown_ms = j.get("cooldown_ms", 0).asInt();
        row.range = j.get("range", 0.0f).asFloat();
        row.mp_cost = j.get("mp_cost", 0).asInt();
        row.damage = j.get("damage", 0).asInt();
        row.damage_type = j.get("damage_type", "PHYSICAL").asString();
        row.target_type = j.get("target_type", "SECTOR").asString();
        row.radius = j.get("radius", row.range).asFloat();
        row.angle_deg = j.get("angle_deg", 120.0f).asFloat();
        row.target_limit = j.get("target_limit", 0).asInt();
        row.base_damage = j.isMember("base_damage") ? j["base_damage"].asInt() : row.damage;
        if (!j.isMember("damage"))
            row.damage = row.base_damage;
        row.power_scale = j.get("power_scale", 1.0f).asFloat();
        row.telegraph_ms = j.get("telegraph_ms", 0).asInt();
        row.projectile_speed = j.get("projectile_speed", 0.0f).asFloat();
        row.buff_id = j.get("buff_id", 0).asUInt();

        if (row.skill_id == 0 || row.name.empty() || row.cooldown_ms < 0 || row.range < 0.0f ||
            row.radius < 0.0f || row.angle_deg < 0.0f || row.angle_deg > 360.0f ||
            row.target_limit < 0 ||
            row.mp_cost < 0 || row.damage < 0 || row.base_damage < 0 || row.power_scale < 0.0f ||
            row.telegraph_ms < 0 || row.projectile_speed < 0.0f ||
            !IsValidDamageType(row.damage_type) || !IsValidSkillTargetType(row.target_type)) {
            if (err)
                *err = "skills.json invalid row skill_id=" + std::to_string(row.skill_id);
            return false;
        }
        if (out->count(row.skill_id)) {
            if (err)
                *err = "skills.json duplicate skill_id=" + std::to_string(row.skill_id);
            return false;
        }
        (*out)[row.skill_id] = std::move(row);
    }
    return true;
}

bool LoadBuffsTable(const std::string &path, std::unordered_map<uint32_t, BuffTableRow> *out,
                    std::string *err) {
    Json::Value root;
    if (!ParseJsonFile(path, &root, err))
        return false;
    const Json::Value &arr = root.isMember("buffs") ? root["buffs"] : root;
    if (!arr.isArray()) {
        if (err)
            *err = "buffs.json must contain a 'buffs' array";
        return false;
    }
    out->clear();
    for (Json::ArrayIndex i = 0; i < arr.size(); ++i) {
        const auto &j = arr[i];
        if (!j.isObject() || !j.isMember("buff_id")) {
            if (err)
                *err = "buffs.json entry #" + std::to_string(i) + " missing buff_id";
            return false;
        }
        BuffTableRow row;
        row.buff_id = j["buff_id"].asUInt();
        row.name = j.get("name", "").asString();
        row.kind = j.get("kind", "").asString();
        row.duration_ms = j.get("duration_ms", 0).asInt();
        row.tick_interval_ms = j.get("tick_interval_ms", 0).asInt();
        row.value = j.get("value", 0.0f).asFloat();
        row.crit_chance_add = j.get("crit_chance_add", 0.0f).asFloat();
        row.attack_pct = j.get("attack_pct", 0.0f).asFloat();
        row.damage_type = j.get("damage_type", "MAGICAL").asString();

        if (row.buff_id == 0 || row.name.empty() || !IsValidBuffKind(row.kind) ||
            row.duration_ms <= 0 || row.tick_interval_ms < 0 ||
            (row.kind == "DOT" && (row.tick_interval_ms <= 0 || row.value <= 0.0f)) ||
            (row.kind == "SHIELD" && row.value <= 0.0f) ||
            (row.kind == "MOVE_SPEED_MOD" && (row.value <= -0.95f || row.value > 2.0f)) ||
            !IsValidDamageType(row.damage_type)) {
            if (err)
                *err = "buffs.json invalid row buff_id=" + std::to_string(row.buff_id);
            return false;
        }
        if (out->count(row.buff_id)) {
            if (err)
                *err = "buffs.json duplicate buff_id=" + std::to_string(row.buff_id);
            return false;
        }
        (*out)[row.buff_id] = std::move(row);
    }
    return true;
}

bool LoadMonstersTable(const std::string &path, std::unordered_map<uint32_t, MonsterTableRow> *out,
                       std::string *err) {
    Json::Value root;
    if (!ParseJsonFile(path, &root, err))
        return false;
    const Json::Value &arr = root.isMember("monsters") ? root["monsters"] : root;
    if (!arr.isArray()) {
        if (err)
            *err = "monsters.json must contain a 'monsters' array";
        return false;
    }
    out->clear();
    for (Json::ArrayIndex i = 0; i < arr.size(); ++i) {
        const auto &j = arr[i];
        if (!j.isObject() || !j.isMember("template_id")) {
            if (err)
                *err = "monsters.json entry #" + std::to_string(i) + " missing template_id";
            return false;
        }
        MonsterTableRow row;
        row.template_id = j["template_id"].asUInt();
        row.name = j.get("name", "").asString();
        row.is_boss = j.get("is_boss", false).asBool();
        row.max_hp = j.get("max_hp", 0).asInt();
        row.attack = j.get("attack", 0).asInt();
        row.spell_power = j.get("spell_power", 0).asInt();
        row.defense = j.get("defense", 0).asInt();
        row.magic_resistance = j.get("magic_resistance", 0).asInt();
        row.move_speed = j.get("move_speed", 0.0f).asFloat();
        row.aggro_radius = j.get("aggro_radius", 0.0f).asFloat();
        row.leash_radius = j.get("leash_radius", 0.0f).asFloat();
        row.attack_range = j.get("attack_range", 0.0f).asFloat();
        row.attack_cooldown_ms = j.get("attack_cooldown_ms", 0).asInt();
        row.basic_skill_id = j.get("basic_skill_id", 0).asUInt();
        row.special_skill_id = j.get("special_skill_id", 0).asUInt();
        row.special_cooldown_ms = j.get("special_cooldown_ms", 0).asInt();
        row.respawn_sec = j.get("respawn_sec", 0).asInt();
        row.loot_top_n = j.get("loot_top_n", 1).asInt();

        if (row.template_id == 0 || row.name.empty() || row.max_hp <= 0 || row.attack < 0 ||
            row.spell_power < 0 || row.defense < 0 || row.magic_resistance < 0 ||
            row.move_speed <= 0.0f || row.aggro_radius < 0.0f ||
            row.leash_radius < row.aggro_radius || row.attack_range <= 0.0f ||
            row.attack_cooldown_ms <= 0 || row.special_cooldown_ms < 0 || row.respawn_sec < 0 ||
            row.loot_top_n <= 0) {
            if (err)
                *err = "monsters.json invalid row template_id=" + std::to_string(row.template_id);
            return false;
        }
        if (j.isMember("loot")) {
            const auto &loot_arr = j["loot"];
            if (!loot_arr.isArray()) {
                if (err)
                    *err = "monsters.json loot must be an array for template_id=" +
                           std::to_string(row.template_id);
                return false;
            }
            for (Json::ArrayIndex k = 0; k < loot_arr.size(); ++k) {
                const auto &lj = loot_arr[k];
                if (!lj.isObject() || !lj.isMember("item_id")) {
                    if (err)
                        *err = "monsters.json invalid loot entry for template_id=" +
                               std::to_string(row.template_id);
                    return false;
                }
                MonsterLootRow lr;
                lr.item_id = lj["item_id"].asUInt();
                lr.min_count = lj.get("min_count", 1).asUInt();
                lr.max_count = lj.get("max_count", lr.min_count).asUInt();
                lr.drop_chance = lj.get("drop_chance", 1.0f).asFloat();
                if (lr.item_id == 0 || lr.min_count == 0 || lr.max_count < lr.min_count ||
                    lr.drop_chance < 0.0f || lr.drop_chance > 1.0f) {
                    if (err)
                        *err = "monsters.json invalid loot values for template_id=" +
                               std::to_string(row.template_id);
                    return false;
                }
                row.loot.push_back(lr);
            }
        }
        if (out->count(row.template_id)) {
            if (err)
                *err = "monsters.json duplicate template_id=" + std::to_string(row.template_id);
            return false;
        }
        (*out)[row.template_id] = std::move(row);
    }
    return true;
}

bool LoadSpawnsTable(const std::string &path, std::vector<SpawnPointRow> *out, std::string *err) {
    Json::Value root;
    if (!ParseJsonFile(path, &root, err))
        return false;
    const Json::Value &arr = root.isMember("spawns") ? root["spawns"] : root;
    if (!arr.isArray()) {
        if (err)
            *err = "spawns.json must contain a 'spawns' array";
        return false;
    }
    out->clear();
    std::unordered_set<uint32_t> seen_ids;
    for (Json::ArrayIndex i = 0; i < arr.size(); ++i) {
        const auto &j = arr[i];
        if (!j.isObject() || !j.isMember("spawn_id")) {
            if (err)
                *err = "spawns.json entry #" + std::to_string(i) + " missing spawn_id";
            return false;
        }
        SpawnPointRow row;
        row.spawn_id = j["spawn_id"].asUInt();
        row.map_template_id = j.get("map_template_id", 0).asUInt64();
        row.monster_template_id = j.get("monster_template_id", 0).asUInt();
        row.x = j.get("x", 0.0f).asFloat();
        row.y = j.get("y", 0.0f).asFloat();
        row.z = j.get("z", 0.0f).asFloat();
        row.count = j.get("count", 1).asUInt();
        row.patrol_radius = j.get("patrol_radius", 4.0f).asFloat();
        row.scatter_radius = j.get("scatter_radius", 2.0f).asFloat();
        if (row.spawn_id == 0 || row.map_template_id == 0 || row.monster_template_id == 0 ||
            row.count == 0 || row.count > 100 || row.patrol_radius < 0.0f ||
            row.scatter_radius < 0.0f) {
            if (err)
                *err = "spawns.json invalid row spawn_id=" + std::to_string(row.spawn_id);
            return false;
        }
        if (!seen_ids.insert(row.spawn_id).second) {
            if (err)
                *err = "spawns.json duplicate spawn_id=" + std::to_string(row.spawn_id);
            return false;
        }
        out->push_back(row);
    }
    return true;
}

bool ValidateCrossReferences(const ConfigTableSnapshot &snap, std::string *err) {
    for (const auto &kv : snap.skills) {
        const auto &sk = kv.second;
        if (sk.buff_id != 0 && snap.FindBuff(sk.buff_id) == nullptr) {
            if (err)
                *err = "skills.json skill_id=" + std::to_string(sk.skill_id) +
                       " references unknown buff_id=" + std::to_string(sk.buff_id);
            return false;
        }
    }
    for (const auto &kv : snap.monsters) {
        const auto &m = kv.second;
        if (m.basic_skill_id != 0 && snap.FindSkill(m.basic_skill_id) == nullptr) {
            if (err)
                *err = "monsters.json template_id=" + std::to_string(m.template_id) +
                       " references unknown basic_skill_id=" + std::to_string(m.basic_skill_id);
            return false;
        }
        if (m.special_skill_id != 0 && snap.FindSkill(m.special_skill_id) == nullptr) {
            if (err)
                *err = "monsters.json template_id=" + std::to_string(m.template_id) +
                       " references unknown special_skill_id=" + std::to_string(m.special_skill_id);
            return false;
        }
        for (const auto &lr : m.loot) {
            if (snap.FindItem(lr.item_id) == nullptr) {
                if (err)
                    *err = "monsters.json template_id=" + std::to_string(m.template_id) +
                           " references unknown loot item_id=" + std::to_string(lr.item_id);
                return false;
            }
        }
    }
    for (const auto &sp : snap.spawns) {
        if (snap.FindMonster(sp.monster_template_id) == nullptr) {
            if (err)
                *err = "spawns.json spawn_id=" + std::to_string(sp.spawn_id) +
                       " references unknown monster_template_id=" +
                       std::to_string(sp.monster_template_id);
            return false;
        }
    }
    return true;
}

bool LoadTuningTable(const std::string &path, ServerTuningTable *out, std::string *err) {
    Json::Value root;
    if (!ParseJsonFile(path, &root, err))
        return false;
    if (!root.isObject()) {
        if (err)
            *err = "server_tuning.json must be a JSON object";
        return false;
    }
    ServerTuningTable t;
    t.max_bag_soft_cap = root.get("max_bag_soft_cap", 999999).asInt64();
    t.chat_cooldown_ms = root.get("chat_cooldown_ms", 1000).asInt();
    t.max_mail_attachments = root.get("max_mail_attachments", 8).asInt();
    t.maintenance_default_notice =
        root.get("maintenance_default_notice", "server under maintenance").asString();
    if (t.max_bag_soft_cap <= 0 || t.chat_cooldown_ms < 0 || t.max_mail_attachments <= 0 ||
        t.max_mail_attachments > 64) {
        if (err)
            *err = "server_tuning.json values out of valid range";
        return false;
    }
    *out = std::move(t);
    return true;
}

}  // namespace

ConfigTableCenter &ConfigTableCenter::Instance() {
    static ConfigTableCenter inst;
    return inst;
}

ConfigTableCenter::ConfigTableCenter() {
    auto init = std::make_shared<ConfigTableSnapshot>();
    PopulateDefaultHeroes(&init->heroes);
    active_ = std::move(init);
}

bool ConfigTableCenter::LoadFromDir(const std::string &tables_dir, std::string *err) {
    std::lock_guard<std::mutex> lk(reload_mu_);
    tables_dir_ = tables_dir;
    return LoadAndPublishLocked(tables_dir_, err);
}

bool ConfigTableCenter::Reload(std::string *err) {
    std::lock_guard<std::mutex> lk(reload_mu_);
    const std::string dir = tables_dir_.empty() ? "config/tables" : tables_dir_;
    return LoadAndPublishLocked(dir, err);
}

bool ConfigTableCenter::LoadAndPublishLocked(const std::string &dir, std::string *err) {
    auto fail = [&](const std::string &msg) {
        ++reload_fail_count_;
        last_error_ = msg;
        if (err)
            *err = msg;
        LOG_ERROR << "ConfigTableCenter reload failed (kept previous snapshot): " << msg;
        return false;
    };

    if (dir.empty())
        return fail("tables_dir is empty");

    const std::string items_path = dir + "/items.json";
    const std::string skills_path = dir + "/skills.json";
    const std::string tuning_path = dir + "/server_tuning.json";
    const std::string buffs_path = dir + "/buffs.json";
    const std::string monsters_path = dir + "/monsters.json";
    const std::string spawns_path = dir + "/spawns.json";
    const std::string heroes_path = dir + "/heroes.json";

    auto next = std::make_shared<ConfigTableSnapshot>();
    std::string local_err;
    if (!LoadItemsTable(items_path, &next->items, &local_err))
        return fail(local_err);
    if (!LoadSkillsTable(skills_path, &next->skills, &local_err))
        return fail(local_err);
    if (!LoadTuningTable(tuning_path, &next->tuning, &local_err))
        return fail(local_err);

    const bool has_buffs = FileExists(buffs_path);
    const bool has_monsters = FileExists(monsters_path);
    const bool has_spawns = FileExists(spawns_path);
    const bool has_heroes = FileExists(heroes_path);
    if (has_buffs && !LoadBuffsTable(buffs_path, &next->buffs, &local_err))
        return fail(local_err);
    if (has_monsters && !LoadMonstersTable(monsters_path, &next->monsters, &local_err))
        return fail(local_err);
    if (has_spawns && !LoadSpawnsTable(spawns_path, &next->spawns, &local_err))
        return fail(local_err);
    if (has_heroes) {
        if (!LoadHeroesTable(heroes_path, &next->heroes, &local_err))
            return fail(local_err);
    } else {
        PopulateDefaultHeroes(&next->heroes);
    }

    if (!ValidateCrossReferences(*next, &local_err))
        return fail(local_err);

    // 汇总所有配置表内容生成一致的 bundle SHA-256（供客户端/集群版本比对）
    FileHasher hasher(FileHasher::Algo::Sha256);
    const std::string h_items = FileHasher::HashFile(items_path, FileHasher::Algo::Sha256);
    const std::string h_skills = FileHasher::HashFile(skills_path, FileHasher::Algo::Sha256);
    const std::string h_tuning = FileHasher::HashFile(tuning_path, FileHasher::Algo::Sha256);
    if (h_items.empty() || h_skills.empty() || h_tuning.empty())
        return fail("failed to hash config tables");

    std::string h_buffs = "absent";
    std::string h_monsters = "absent";
    std::string h_spawns = "absent";
    if (has_buffs) {
        h_buffs = FileHasher::HashFile(buffs_path, FileHasher::Algo::Sha256);
        if (h_buffs.empty())
            return fail("failed to hash buffs.json");
    }
    if (has_monsters) {
        h_monsters = FileHasher::HashFile(monsters_path, FileHasher::Algo::Sha256);
        if (h_monsters.empty())
            return fail("failed to hash monsters.json");
    }
    if (has_spawns) {
        h_spawns = FileHasher::HashFile(spawns_path, FileHasher::Algo::Sha256);
        if (h_spawns.empty())
            return fail("failed to hash spawns.json");
    }

    hasher.Update("items:" + h_items + "\nskills:" + h_skills + "\ntuning:" + h_tuning +
                  "\nbuffs:" + h_buffs + "\nmonsters:" + h_monsters + "\nspawns:" + h_spawns +
                  "\n");

    next->version = next_version_++;
    next->loaded_unix_ms = NowUnixMs();
    next->tables_dir = dir;
    next->bundle_sha256 = hasher.FinalizeHex();

    std::atomic_store(&active_, std::shared_ptr<const ConfigTableSnapshot>(next));
    tables_dir_ = dir;
    ++reload_ok_count_;
    last_reload_unix_ms_ = next->loaded_unix_ms;
    last_error_.clear();

    LOG_INFO << "ConfigTableCenter loaded version=" << next->version
             << " items=" << next->items.size() << " skills=" << next->skills.size()
             << " buffs=" << next->buffs.size() << " monsters=" << next->monsters.size()
             << " spawns=" << next->spawns.size()
             << " sha256=" << next->bundle_sha256.substr(0, 12);
    return true;
}

std::shared_ptr<const ConfigTableSnapshot> ConfigTableCenter::Current() const {
    return std::atomic_load(&active_);
}

ConfigTableStatus ConfigTableCenter::Status() const {
    const auto snap = Current();
    std::lock_guard<std::mutex> lk(reload_mu_);
    ConfigTableStatus st;
    if (snap) {
        st.version = snap->version;
        st.item_count = snap->items.size();
        st.skill_count = snap->skills.size();
        st.buff_count = snap->buffs.size();
        st.monster_count = snap->monsters.size();
        st.spawn_count = snap->spawns.size();
        st.tables_dir = snap->tables_dir;
        st.bundle_sha256 = snap->bundle_sha256;
    }
    st.last_reload_unix_ms = last_reload_unix_ms_;
    st.reload_ok_count = reload_ok_count_;
    st.reload_fail_count = reload_fail_count_;
    st.last_error = last_error_;
    return st;
}

void ConfigTableCenter::ResetForTest() {
    std::lock_guard<std::mutex> lk(reload_mu_);
    auto blank = std::make_shared<ConfigTableSnapshot>();
    PopulateDefaultHeroes(&blank->heroes);
    std::atomic_store(&active_, std::shared_ptr<const ConfigTableSnapshot>(blank));
    tables_dir_.clear();
    next_version_ = 1;
    reload_ok_count_ = 0;
    reload_fail_count_ = 0;
    last_reload_unix_ms_ = 0;
    last_error_.clear();
}
