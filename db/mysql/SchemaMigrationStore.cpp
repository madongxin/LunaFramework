/**
 * @file SchemaMigrationStore.cpp
 * @brief schema_migrations 扫描、校验和比对与 MySQL 启动门禁实现
 */

#include "SchemaMigrationStore.h"

#include "Connection.h"
#include "ConnectionPool.h"
#include "FileHash.h"
#include "Logging.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <dirent.h>
#include <map>
#include <sstream>
#include <sys/stat.h>

namespace {

constexpr const char *kCreateSchemaMigrationsSql =
    "CREATE TABLE IF NOT EXISTS schema_migrations ("
    "  version INT NOT NULL PRIMARY KEY,"
    "  name VARCHAR(128) NOT NULL,"
    "  checksum VARCHAR(64) NOT NULL,"
    "  applied_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP"
    ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4";

}  // namespace

SchemaMigrationStore &SchemaMigrationStore::Instance() {
    static SchemaMigrationStore inst;
    return inst;
}

bool SchemaMigrationStore::ParseMigrationFilename(const std::string &filename, int *version,
                                                  std::string *name) {
    static const std::string kSuffix = "_up.sql";
    if (filename.size() <= kSuffix.size() + 2)
        return false;
    if (filename.compare(filename.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0)
        return false;
    const size_t underscore = filename.find('_');
    if (underscore == std::string::npos || underscore == 0)
        return false;
    for (size_t i = 0; i < underscore; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(filename[i])))
            return false;
    }
    const long v = std::strtol(filename.substr(0, underscore).c_str(), nullptr, 10);
    if (v <= 0 || v > 1000000000L)
        return false;
    const size_t name_start = underscore + 1;
    const size_t name_end = filename.size() - kSuffix.size();
    if (name_end <= name_start)
        return false;
    if (version)
        *version = static_cast<int>(v);
    if (name)
        *name = filename.substr(name_start, name_end - name_start);
    return true;
}

bool SchemaMigrationStore::ScanMigrationsDir(const std::string &migrations_dir,
                                             std::vector<SchemaMigrationEntry> *out,
                                             std::string *err) {
    if (!out)
        return false;
    out->clear();
    if (migrations_dir.empty()) {
        if (err)
            *err = "migrations_dir is empty";
        return false;
    }
    DIR *dir = ::opendir(migrations_dir.c_str());
    if (!dir) {
        if (err)
            *err = "cannot open migrations dir: " + migrations_dir;
        return false;
    }
    std::map<int, SchemaMigrationEntry> by_version;
    while (struct dirent *ent = ::readdir(dir)) {
        const std::string fname(ent->d_name);
        int version = 0;
        std::string name;
        if (!ParseMigrationFilename(fname, &version, &name))
            continue;
        const std::string full = migrations_dir + "/" + fname;
        struct stat st {};
        if (::stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
            continue;
        if (by_version.count(version)) {
            ::closedir(dir);
            if (err)
                *err = "duplicate migration version " + std::to_string(version);
            return false;
        }
        const std::string sha = FileHasher::HashFile(full, FileHasher::Algo::Sha256);
        if (sha.empty()) {
            ::closedir(dir);
            if (err)
                *err = "failed to hash migration file: " + full;
            return false;
        }
        SchemaMigrationEntry entry;
        entry.version = version;
        entry.name = std::move(name);
        entry.path = full;
        entry.checksum = sha;
        by_version[version] = std::move(entry);
    }
    ::closedir(dir);
    for (auto &kv : by_version)
        out->push_back(std::move(kv.second));
    return true;
}

SchemaVerifyReport SchemaMigrationStore::EvaluateSchemaState(
    const std::vector<SchemaMigrationEntry> &expected,
    const std::vector<SchemaMigrationEntry> &applied, bool allow_ahead) {
    SchemaVerifyReport r;
    r.db_available = true;

    std::map<int, const SchemaMigrationEntry *> exp_map;
    for (const auto &e : expected) {
        exp_map[e.version] = &e;
        if (e.version > r.expected_max_version)
            r.expected_max_version = e.version;
    }
    std::map<int, const SchemaMigrationEntry *> app_map;
    for (const auto &a : applied) {
        app_map[a.version] = &a;
        if (a.version > r.applied_max_version)
            r.applied_max_version = a.version;
    }

    for (const auto &kv : exp_map) {
        auto it = app_map.find(kv.first);
        if (it == app_map.end()) {
            r.missing_versions.push_back(kv.first);
        } else if (!kv.second->checksum.empty() && !it->second->checksum.empty() &&
                   it->second->checksum != kv.second->checksum) {
            SchemaChecksumMismatch mm;
            mm.version = kv.first;
            mm.name = kv.second->name;
            mm.expected_checksum = kv.second->checksum;
            mm.applied_checksum = it->second->checksum;
            r.checksum_mismatches.push_back(std::move(mm));
        }
    }
    for (const auto &kv : app_map) {
        if (!exp_map.count(kv.first))
            r.ahead_versions.push_back(kv.first);
    }

    const bool ahead_blocked = !allow_ahead && !r.ahead_versions.empty();
    r.ok = r.missing_versions.empty() && r.checksum_mismatches.empty() && !ahead_blocked;

    std::ostringstream os;
    if (r.ok) {
        os << "ok (applied=" << r.applied_max_version << " expected=" << r.expected_max_version;
        if (!r.ahead_versions.empty())
            os << " ahead=" << r.ahead_versions.size();
        os << ")";
    } else {
        os << "schema mismatch: applied=" << r.applied_max_version
           << " expected=" << r.expected_max_version;
        if (!r.missing_versions.empty()) {
            os << " missing=[";
            for (size_t i = 0; i < r.missing_versions.size(); ++i) {
                if (i)
                    os << ",";
                os << r.missing_versions[i];
            }
            os << "]";
        }
        if (!r.checksum_mismatches.empty()) {
            os << " checksum_drift=[";
            for (size_t i = 0; i < r.checksum_mismatches.size(); ++i) {
                if (i)
                    os << ",";
                os << r.checksum_mismatches[i].version;
            }
            os << "]";
        }
        if (ahead_blocked) {
            os << " ahead_disallowed=[";
            for (size_t i = 0; i < r.ahead_versions.size(); ++i) {
                if (i)
                    os << ",";
                os << r.ahead_versions[i];
            }
            os << "]";
        }
    }
    r.summary = os.str();
    return r;
}

bool SchemaMigrationStore::EnsureTable(std::string *err) {
    auto *pool = ConnectionPool::getconnectionPool();
    if (!pool || !pool->isInitialized()) {
        if (err)
            *err = "MySQL pool not initialized";
        return false;
    }
    auto conn = pool->getConnection();
    if (!conn) {
        if (err)
            *err = "failed to get MySQL connection";
        return false;
    }
    if (!conn->update(kCreateSchemaMigrationsSql)) {
        if (err)
            *err = "failed to create schema_migrations table";
        return false;
    }
    return true;
}

bool SchemaMigrationStore::LoadApplied(std::vector<SchemaMigrationEntry> *out, std::string *err) {
    if (!out)
        return false;
    out->clear();
    auto *pool = ConnectionPool::getconnectionPool();
    if (!pool || !pool->isInitialized()) {
        if (err)
            *err = "MySQL pool not initialized";
        return false;
    }
    auto conn = pool->getConnection();
    if (!conn) {
        if (err)
            *err = "failed to get MySQL connection";
        return false;
    }
    MYSQL_RES *res =
        conn->query("SELECT version, name, checksum FROM schema_migrations ORDER BY version ASC");
    if (!res) {
        if (err)
            *err = "schema_migrations table missing or unreadable";
        return false;
    }
    MYSQL_ROW row = nullptr;
    while ((row = ::mysql_fetch_row(res)) != nullptr) {
        SchemaMigrationEntry e;
        if (row[0])
            e.version = std::atoi(row[0]);
        if (row[1])
            e.name = row[1];
        if (row[2])
            e.checksum = row[2];
        if (e.version > 0)
            out->push_back(std::move(e));
    }
    ::mysql_free_result(res);
    return true;
}

SchemaVerifyReport SchemaMigrationStore::VerifyDatabase(const std::string &migrations_dir,
                                                        bool allow_ahead) {
    SchemaVerifyReport r;
    std::vector<SchemaMigrationEntry> expected;
    std::string err;
    if (!ScanMigrationsDir(migrations_dir, &expected, &err)) {
        r.ok = false;
        r.summary = "scan failed: " + err;
        return r;
    }
    std::vector<SchemaMigrationEntry> applied;
    if (!LoadApplied(&applied, &err)) {
        r.ok = false;
        r.db_available = false;
        for (const auto &e : expected) {
            if (e.version > r.expected_max_version)
                r.expected_max_version = e.version;
            r.missing_versions.push_back(e.version);
        }
        r.summary = "load schema_migrations failed: " + err +
                    " (run ./scripts/migrate_db.sh or ./scripts/migrate_db.sh baseline)";
        return r;
    }
    return EvaluateSchemaState(expected, applied, allow_ahead);
}
