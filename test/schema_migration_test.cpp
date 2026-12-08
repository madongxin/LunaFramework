/**
 * @file schema_migration_test.cpp
 * @brief SchemaMigrationStore 离线单测：文件名解析、目录扫描 SHA-256、缺失/漂移/领先判定
 */

#include "SchemaMigrationStore.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

std::string MakeTempDir() {
    char tmpl[] = "/tmp/lunaserver_schema_test_XXXXXX";
    char *dir = ::mkdtemp(tmpl);
    assert(dir != nullptr);
    return std::string(dir);
}

void WriteFile(const std::string &path, const std::string &content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    assert(out.good());
    out << content;
}

void CleanupDir(const std::string &dir, const std::vector<std::string> &files) {
    for (const auto &f : files)
        ::unlink((dir + "/" + f).c_str());
    ::rmdir(dir.c_str());
}

void TestParseFilename() {
    int ver = 0;
    std::string name;
    assert(SchemaMigrationStore::ParseMigrationFilename("0001_player_profile_up.sql", &ver, &name));
    assert(ver == 1 && name == "player_profile");

    assert(SchemaMigrationStore::ParseMigrationFilename("0005_gm_audit_log_up.sql", &ver, &name));
    assert(ver == 5 && name == "gm_audit_log");

    // down.sql 与非法名必须被忽略
    assert(!SchemaMigrationStore::ParseMigrationFilename("0001_player_profile_down.sql", &ver, &name));
    assert(!SchemaMigrationStore::ParseMigrationFilename("readme.md", &ver, &name));
    assert(!SchemaMigrationStore::ParseMigrationFilename("abc_foo_up.sql", &ver, &name));
    assert(!SchemaMigrationStore::ParseMigrationFilename("0000_zero_up.sql", &ver, &name));
    assert(!SchemaMigrationStore::ParseMigrationFilename("0001__up.sql", &ver, &name) || name == "_");
    std::cout << "PASS: parse filename\n";
}

void TestScanAndEvaluate() {
    const std::string dir = MakeTempDir();
    const std::vector<std::string> files = {
        "0002_second_up.sql",
        "0001_first_up.sql",
        "0002_second_down.sql",
        "notes.txt",
    };
    WriteFile(dir + "/0001_first_up.sql", "CREATE TABLE t1 (id INT);\n");
    WriteFile(dir + "/0002_second_up.sql", "CREATE TABLE t2 (id INT);\n");
    WriteFile(dir + "/0002_second_down.sql", "DROP TABLE t2;\n");
    WriteFile(dir + "/notes.txt", "ignore me\n");

    std::vector<SchemaMigrationEntry> expected;
    std::string err;
    assert(SchemaMigrationStore::ScanMigrationsDir(dir, &expected, &err));
    assert(expected.size() == 2);
    assert(expected[0].version == 1 && expected[0].name == "first");
    assert(expected[1].version == 2 && expected[1].name == "second");
    assert(expected[0].checksum.size() == 64);
    assert(expected[1].checksum.size() == 64);
    assert(expected[0].checksum != expected[1].checksum);

    // 1) 完全匹配 → OK
    {
        auto rep = SchemaMigrationStore::EvaluateSchemaState(expected, expected, true);
        assert(rep.ok);
        assert(rep.expected_max_version == 2);
        assert(rep.applied_max_version == 2);
        assert(rep.missing_versions.empty());
        assert(rep.checksum_mismatches.empty());
    }

    // 2) 缺失迁移 2 → FAIL
    {
        std::vector<SchemaMigrationEntry> applied = {expected[0]};
        auto rep = SchemaMigrationStore::EvaluateSchemaState(expected, applied, true);
        assert(!rep.ok);
        assert(rep.applied_max_version == 1);
        assert(rep.missing_versions.size() == 1 && rep.missing_versions[0] == 2);
    }

    // 3) 校验和漂移 → FAIL
    {
        auto applied = expected;
        applied[0].checksum = "0000000000000000000000000000000000000000000000000000000000000000";
        auto rep = SchemaMigrationStore::EvaluateSchemaState(expected, applied, true);
        assert(!rep.ok);
        assert(rep.checksum_mismatches.size() == 1);
        assert(rep.checksum_mismatches[0].version == 1);
    }

    // 4) DB 领先（滚动升级场景）：allow_ahead=true 通过，false 拒绝
    {
        auto applied = expected;
        SchemaMigrationEntry v3;
        v3.version = 3;
        v3.name = "future";
        v3.checksum = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
        applied.push_back(v3);

        auto rep_allow = SchemaMigrationStore::EvaluateSchemaState(expected, applied, true);
        assert(rep_allow.ok);
        assert(rep_allow.ahead_versions.size() == 1 && rep_allow.ahead_versions[0] == 3);

        auto rep_strict = SchemaMigrationStore::EvaluateSchemaState(expected, applied, false);
        assert(!rep_strict.ok);
        assert(rep_strict.ahead_versions.size() == 1 && rep_strict.ahead_versions[0] == 3);
    }

    CleanupDir(dir, files);
    std::cout << "PASS: scan and evaluate\n";
}

void TestRepoMigrationsDirValid() {
    std::vector<SchemaMigrationEntry> entries;
    std::string err;
    assert(SchemaMigrationStore::ScanMigrationsDir("config/migrations", &entries, &err));
    assert(entries.size() >= 5);
    assert(entries.front().version == 1);
    assert(entries.back().version >= 5);
    std::cout << "PASS: repo config/migrations valid (" << entries.size() << " files)\n";
}

}  // namespace

int main() {
    TestParseFilename();
    TestScanAndEvaluate();
    TestRepoMigrationsDirValid();
    std::cout << "schema_migration_test PASS\n";
    return 0;
}
