/**
 * @file ConfigTableCenter.cpp
 * @brief 策划配置表中心：JSON 校验、SHA-256 摘要与双缓冲原子热更新实现
 */

#include "ConfigTableCenter.h"

#include "FileHash.h"
#include "Logging.h"

#include <atomic>
#include <chrono>
#include <fstream>
#include <json/json.h>
#include <sstream>

namespace {

int64_t NowUnixMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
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
        row.cooldown_ms = j.get("cooldown_ms", 0).asInt();
        row.range = j.get("range", 0.0f).asFloat();
        row.mp_cost = j.get("mp_cost", 0).asInt();
        row.damage = j.get("damage", 0).asInt();
        if (row.skill_id == 0 || row.name.empty() || row.cooldown_ms < 0 || row.range < 0.0f ||
            row.mp_cost < 0 || row.damage < 0) {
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

ConfigTableCenter::ConfigTableCenter()
    : active_(std::make_shared<ConfigTableSnapshot>()) {}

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

    auto next = std::make_shared<ConfigTableSnapshot>();
    std::string local_err;
    if (!LoadItemsTable(items_path, &next->items, &local_err))
        return fail(local_err);
    if (!LoadSkillsTable(skills_path, &next->skills, &local_err))
        return fail(local_err);
    if (!LoadTuningTable(tuning_path, &next->tuning, &local_err))
        return fail(local_err);

    // 汇总所有配置表内容生成一致的 bundle SHA-256（供客户端/集群版本比对）
    FileHasher hasher(FileHasher::Algo::Sha256);
    const std::string h1 = FileHasher::HashFile(items_path, FileHasher::Algo::Sha256);
    const std::string h2 = FileHasher::HashFile(skills_path, FileHasher::Algo::Sha256);
    const std::string h3 = FileHasher::HashFile(tuning_path, FileHasher::Algo::Sha256);
    if (h1.empty() || h2.empty() || h3.empty())
        return fail("failed to hash config tables");
    hasher.Update("items:" + h1 + "\nskills:" + h2 + "\ntuning:" + h3 + "\n");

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
    std::atomic_store(&active_, std::shared_ptr<const ConfigTableSnapshot>(
                                    std::make_shared<ConfigTableSnapshot>()));
    tables_dir_.clear();
    next_version_ = 1;
    reload_ok_count_ = 0;
    reload_fail_count_ = 0;
    last_reload_unix_ms_ = 0;
    last_error_.clear();
}
