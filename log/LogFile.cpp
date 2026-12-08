/**
 * @file LogFile.cpp
 * @brief 日志文件 fopen/a+、fwrite_unlocked、按体积重命名归档与按份数/天数清理
 */
#include "LogFile.h"

#include "LogEnvConfig.h"
#include "TimeStamp.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

// 判断 suffix 是否符合 YYYYMMDD-HHMMSS 或 YYYYMMDD-HHMMSS.<digits>
bool IsRotatedTimestampSuffix(const std::string &suffix) {
    if (suffix.size() < 15)
        return false;
    for (int i = 0; i < 8; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(suffix[i])))
            return false;
    }
    if (suffix[8] != '-')
        return false;
    for (int i = 9; i < 15; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(suffix[i])))
            return false;
    }
    if (suffix.size() == 15)
        return true;
    if (suffix[15] != '.' || suffix.size() == 16)
        return false;
    for (size_t i = 16; i < suffix.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(suffix[i])))
            return false;
    }
    return true;
}

std::string FormatRollTimestamp(time_t t) {
    struct tm tm_buf {};
    ::localtime_r(&t, &tm_buf);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d-%02d%02d%02d", tm_buf.tm_year + 1900,
                  tm_buf.tm_mon + 1, tm_buf.tm_mday, tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
    return buf;
}

bool FileExists(const std::string &path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0;
}

}  // namespace

LogFile::LogFile(const char *filepath, int max_backup_files, int max_age_days)
    : fp_(nullptr)
    , written_bytes_(0)
    , lastwrite_(0)
    , lastflush_(0)
    , max_backup_files_(max_backup_files >= 0 ? max_backup_files : LogMaxBackupFilesFromEnv())
    , max_age_days_(max_age_days >= 0 ? max_age_days : LogMaxAgeDaysFromEnv()) {
    if (filepath && filepath[0] != '\0') {
        filepath_ = filepath;
        OpenCurrentFile();
    }
    if (!fp_) {
        filepath_ =
            std::string("./log/LogFile_") + TimeStamp::Now().ToFormattedDefaultLogString() + ".log";
        OpenCurrentFile();
    }
    if (!fp_) {
        filepath_ = "/tmp/lunaserver.log";
        OpenCurrentFile();
    }
    if (!filepath_.empty()) {
        PruneRotatedLogs(filepath_, max_backup_files_, max_age_days_);
    }
}

LogFile::~LogFile() {
    if (fp_) {
        Flush();
        ::fclose(fp_);
        fp_ = nullptr;
    }
}

bool LogFile::OpenCurrentFile() {
    fp_ = ::fopen(filepath_.c_str(), "a+");
    if (!fp_)
        return false;
    struct stat st {};
    if (::stat(filepath_.c_str(), &st) == 0 && st.st_size > 0) {
        written_bytes_ = static_cast<int64_t>(st.st_size);
    } else {
        written_bytes_ = 0;
    }
    return true;
}

/** fwrite_unlocked；累计 written_bytes_，必要时 Flush */
void LogFile::Write(const char *data, int len) {
    if (!fp_ || len <= 0)
        return;
    int pos = 0;
    while (pos != len) {
        // 使用无锁版本加快写入速度，一般一个系统只有一个后端日志系统。
        const size_t n = ::fwrite_unlocked(data + pos, sizeof(char), len - pos, fp_);
        if (n == 0)
            break;
        pos += static_cast<int>(n);
    }
    time_t now = ::time(nullptr);
    if (pos != 0) {
        lastwrite_ = now;
        written_bytes_ += pos;
    }
    if (lastwrite_ - lastflush_ > FlushInterval) {
        Flush();
        lastflush_ = now;
    }
}

bool LogFile::Roll() {
    if (filepath_.empty())
        return false;
    if (fp_) {
        Flush();
        ::fclose(fp_);
        fp_ = nullptr;
    }
    const time_t now = ::time(nullptr);
    const std::string stamp = FormatRollTimestamp(now);
    std::string rotated = filepath_ + "." + stamp;
    for (int seq = 1; FileExists(rotated) && seq < 10000; ++seq) {
        rotated = filepath_ + "." + stamp + "." + std::to_string(seq);
    }
    if (FileExists(filepath_)) {
        (void)::rename(filepath_.c_str(), rotated.c_str());
    }
    const bool reopened = OpenCurrentFile();
    PruneRotatedLogs(filepath_, max_backup_files_, max_age_days_, now);
    return reopened;
}

int64_t LogFile::writtenbytes() const { return written_bytes_; }

/** fflush；更新 lastflush_ */
void LogFile::Flush() {
    if (fp_)
        ::fflush(fp_);
}

size_t LogFile::PruneRotatedLogs(const std::string &base_filepath, int max_backup_files,
                                 int max_age_days, time_t now_sec) {
    if (base_filepath.empty() || (max_backup_files <= 0 && max_age_days <= 0))
        return 0;
    const size_t slash = base_filepath.rfind('/');
    const std::string dir_path = (slash == std::string::npos) ? "." : base_filepath.substr(0, slash);
    const std::string base_name =
        (slash == std::string::npos) ? base_filepath : base_filepath.substr(slash + 1);
    if (base_name.empty())
        return 0;

    DIR *dir = ::opendir(dir_path.c_str());
    if (!dir)
        return 0;

    const std::string prefix = base_name + ".";
    struct RotatedCandidate {
        std::string full_path;
        std::string name;
        time_t mtime = 0;
    };
    std::vector<RotatedCandidate> cands;
    while (struct dirent *ent = ::readdir(dir)) {
        const std::string fname(ent->d_name);
        if (fname.size() <= prefix.size() || fname.compare(0, prefix.size(), prefix) != 0)
            continue;
        const std::string suffix = fname.substr(prefix.size());
        if (!IsRotatedTimestampSuffix(suffix))
            continue;
        const std::string full = dir_path + "/" + fname;
        struct stat st {};
        if (::stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
            continue;
        cands.push_back({full, fname, st.st_mtime});
    }
    ::closedir(dir);

    // 按修改时间从新到旧排序（同秒按文件名降序，保留最新归档）
    std::sort(cands.begin(), cands.end(), [](const RotatedCandidate &a, const RotatedCandidate &b) {
        if (a.mtime != b.mtime)
            return a.mtime > b.mtime;
        return a.name > b.name;
    });

    const time_t now = (now_sec > 0) ? now_sec : ::time(nullptr);
    const int64_t max_age_sec = static_cast<int64_t>(max_age_days) * 86400;

    size_t deleted = 0;
    size_t kept = 0;
    for (const auto &c : cands) {
        const bool expired =
            (max_age_days > 0) && (now > c.mtime) && ((now - c.mtime) > max_age_sec);
        const bool over_count =
            (max_backup_files > 0) && (kept >= static_cast<size_t>(max_backup_files));
        if (expired || over_count) {
            if (::unlink(c.full_path.c_str()) == 0)
                ++deleted;
        } else {
            ++kept;
        }
    }
    return deleted;
}
