/**
 * @file log_retention_test.cpp
 * @brief 日志按体积滚动归档与按份数/天数清理单元测试
 */

#include "LogFile.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <dirent.h>
#include <fstream>
#include <iostream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#include <vector>

namespace {

std::string MakeTempDir() {
    char tmpl[] = "/tmp/lunaserver_log_ret_XXXXXX";
    char *d = ::mkdtemp(tmpl);
    assert(d != nullptr);
    return std::string(d);
}

std::vector<std::string> ListFiles(const std::string &dir) {
    std::vector<std::string> out;
    DIR *d = ::opendir(dir.c_str());
    assert(d != nullptr);
    while (struct dirent *e = ::readdir(d)) {
        const std::string n(e->d_name);
        if (n == "." || n == "..")
            continue;
        out.push_back(n);
    }
    ::closedir(d);
    return out;
}

void CleanupDir(const std::string &dir) {
    for (const auto &f : ListFiles(dir))
        ::unlink((dir + "/" + f).c_str());
    ::rmdir(dir.c_str());
}

void TouchFileWithMtime(const std::string &path, time_t mtime) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    assert(out.good());
    out << "log line\n";
    out.close();
    struct utimbuf tb {};
    tb.actime = mtime;
    tb.modtime = mtime;
    assert(::utime(path.c_str(), &tb) == 0);
}

void TestRollAndCountLimit() {
    const std::string dir = MakeTempDir();
    const std::string base = dir + "/gateway.log";
    // 无关文件不得被误删
    TouchFileWithMtime(dir + "/gateway.log.keepme", ::time(nullptr) - 30 * 86400);
    TouchFileWithMtime(dir + "/other.log.20200101-000000", ::time(nullptr) - 30 * 86400);

    {
        LogFile lf(base.c_str(), /*max_backup_files=*/2, /*max_age_days=*/0);
        const std::string payload(128, 'A');
        for (int i = 0; i < 5; ++i) {
            lf.Write(payload.data(), static_cast<int>(payload.size()));
            assert(lf.Roll());
        }
        lf.Write("active\n", 7);
    }

    // 应保留：active gateway.log + 最多 2 份归档 + 2 个无关文件 = 5 个文件
    const auto files = ListFiles(dir);
    int rotated = 0;
    bool has_active = false;
    bool has_keepme = false;
    bool has_other = false;
    for (const auto &f : files) {
        if (f == "gateway.log")
            has_active = true;
        else if (f == "gateway.log.keepme")
            has_keepme = true;
        else if (f == "other.log.20200101-000000")
            has_other = true;
        else if (f.rfind("gateway.log.", 0) == 0)
            ++rotated;
    }
    assert(has_active);
    assert(has_keepme);
    assert(has_other);
    assert(rotated == 2);

    CleanupDir(dir);
    std::cout << "PASS: roll and max_backup_files limit\n";
}

void TestMaxAgeDaysPrune() {
    const std::string dir = MakeTempDir();
    const std::string base = dir + "/gamelogic.log";
    const time_t now = 1800000000;

    TouchFileWithMtime(base, now - 40 * 86400);  // 活跃文件即使很久不改也不能被删
    TouchFileWithMtime(base + ".20260101-010101", now - 20 * 86400);  // 过期
    TouchFileWithMtime(base + ".20260105-010101", now - 15 * 86400);  // 过期
    TouchFileWithMtime(base + ".20260115-010101", now - 5 * 86400);   // 有效
    TouchFileWithMtime(base + ".20260119-010101", now - 1 * 86400);   // 有效

    const size_t deleted =
        LogFile::PruneRotatedLogs(base, /*max_backup_files=*/10, /*max_age_days=*/14, now);
    assert(deleted == 2);

    const auto files = ListFiles(dir);
    assert(files.size() == 3);  // active + 2 valid rotated

    CleanupDir(dir);
    std::cout << "PASS: max_age_days prune\n";
}

}  // namespace

int main() {
    TestRollAndCountLimit();
    TestMaxAgeDaysPrune();
    std::cout << "log_retention_test PASS\n";
    return 0;
}
