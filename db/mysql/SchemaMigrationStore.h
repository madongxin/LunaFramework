#pragma once

/**
 * @file SchemaMigrationStore.h
 * @brief MySQL schema_migrations 版本表校验与目录扫描（支持启动期 fail-closed 门禁）
 *
 * 扫描 config/migrations/ 下形如 NNNN_<name>_up.sql 的迁移文件，计算 SHA-256 校验和，
 * 并与数据库 schema_migrations 表中的已应用记录比对：
 *   - 缺失迁移（数据库落后于代码）→ 校验失败
 *   - 同版本号校验和漂移（历史迁移文件被篡改）→ 校验失败
 *   - 数据库版本领先于代码 → 默认允许（兼容滚动升级），strict 模式下可拒绝
 */

#include <string>
#include <vector>

struct SchemaMigrationEntry {
    int version = 0;
    std::string name;
    std::string path;
    std::string checksum;
};

struct SchemaChecksumMismatch {
    int version = 0;
    std::string name;
    std::string expected_checksum;
    std::string applied_checksum;
};

struct SchemaVerifyReport {
    bool ok = false;
    bool db_available = false;
    int expected_max_version = 0;
    int applied_max_version = 0;
    std::vector<int> missing_versions;
    std::vector<int> ahead_versions;
    std::vector<SchemaChecksumMismatch> checksum_mismatches;
    std::string summary;
};

class SchemaMigrationStore {
public:
    static SchemaMigrationStore &Instance();

    /** 解析迁移文件名：要求 NNNN_<name>_up.sql（至少 1 位数字前缀）。 */
    static bool ParseMigrationFilename(const std::string &filename, int *version,
                                       std::string *name);

    /** 扫描迁移目录（按 version 升序排列，并计算每个文件的 SHA-256）。 */
    static bool ScanMigrationsDir(const std::string &migrations_dir,
                                  std::vector<SchemaMigrationEntry> *out, std::string *err);

    /** 纯函数比对预期迁移集合与已应用集合（便于离线单元测试）。 */
    static SchemaVerifyReport EvaluateSchemaState(
        const std::vector<SchemaMigrationEntry> &expected,
        const std::vector<SchemaMigrationEntry> &applied, bool allow_ahead = true);

    /** 确保 schema_migrations 表存在。 */
    bool EnsureTable(std::string *err = nullptr);

    /** 从 MySQL 加载 schema_migrations 中已应用的版本列表。 */
    bool LoadApplied(std::vector<SchemaMigrationEntry> *out, std::string *err = nullptr);

    /** 扫描磁盘目录并与 MySQL schema_migrations 表核对。 */
    SchemaVerifyReport VerifyDatabase(const std::string &migrations_dir, bool allow_ahead = true);
};
