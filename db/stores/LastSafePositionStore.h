#pragma once

/**
 * @file LastSafePositionStore.h
 * @brief 玩家上次安全坐标持久化（传送失败回退）
 */

#include <cstdint>
#include <string>

class Connection;

struct LastSafePositionRow {
    uint64_t player_id = 0;
    uint32_t realm_id = 1;
    uint64_t map_template_id = 0;
    float x = 0;
    float y = 0;
    float z = 0;
    float yaw = 0;
    uint64_t position_version = 0;
    bool exists = false;
};

class LastSafePositionStore {
public:
    static LastSafePositionStore &Instance();

    /** 建表 */
    bool EnsureTable();
    bool Available() const { return available_; }

    /** 读上次安全坐标 */
    bool Load(uint64_t player_id, LastSafePositionRow *out, std::string *err);

    /**
     * 版本保护保存。expected_version==0 不校验。
     * upsert_attempted 仅在执行位置写入时置为 true，查询及前置校验不计。
     * 非法坐标（非有限）拒绝且不落库。
     */
    bool Save(const LastSafePositionRow &row, uint64_t expected_version, uint64_t *out_version,
              bool *skipped, std::string *err, std::string *err_code,
              bool *upsert_attempted = nullptr);

    static bool ValidateFinite(const LastSafePositionRow &row, std::string *err_code,
                               std::string *err);

private:
    LastSafePositionStore() = default;
    bool available_ = false;
    bool table_ready_ = false;
};
