#pragma once

/**
 * @file ConfigTableCenter.h
 * @brief 策划配置表只读中心与双缓冲无停服原子热更新
 *
 * 读路径通过 std::atomic_load(shared_ptr<const ConfigTableSnapshot>) 无锁获取不可变快照；
 * 热更新（Reload）在后台构建并完整校验新快照（JSON 语法 + 字段约束 + 重复 ID 检测 + SHA-256），
 * 全部通过后原子替换指针；任意表校验失败则保留旧版本，零局部污染。
 */

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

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
    int32_t cooldown_ms = 0;
    float range = 0.0f;
    int32_t mp_cost = 0;
    int32_t damage = 0;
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
    std::unordered_map<uint32_t, ItemTableRow> items;
    std::unordered_map<uint32_t, SkillTableRow> skills;
    ServerTuningTable tuning;

    const ItemTableRow *FindItem(uint32_t item_id) const {
        auto it = items.find(item_id);
        return it == items.end() ? nullptr : &it->second;
    }
    const SkillTableRow *FindSkill(uint32_t skill_id) const {
        auto it = skills.find(skill_id);
        return it == skills.end() ? nullptr : &it->second;
    }
};

struct ConfigTableStatus {
    uint64_t version = 0;
    int64_t last_reload_unix_ms = 0;
    uint64_t reload_ok_count = 0;
    uint64_t reload_fail_count = 0;
    size_t item_count = 0;
    size_t skill_count = 0;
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
