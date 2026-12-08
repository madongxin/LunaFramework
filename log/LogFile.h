#pragma once

/**
 * @file LogFile.h
 * @brief 日志文件写入、按间隔 flush、按体积滚动归档与历史日志自动清理
 */

#include <cstddef>
#include <cstdint>
#include <stdio.h>
#include <string>
#include <sys/time.h>
#include <unistd.h>
#include "TimeStamp.h"

static const time_t FlushInterval = 3;

class LogFile {
public:
    /**
     * @param filepath 目标日志路径；空时默认 ./log/LogFile_<ts>.log
     * @param max_backup_files 保留归档份数；<0 读 LUNASERVER_LOG_MAX_FILES（默认 14）
     * @param max_age_days 归档最长保留天数；<0 读 LUNASERVER_LOG_MAX_AGE_DAYS（默认 14）
     */
    explicit LogFile(const char *filepath = nullptr, int max_backup_files = -1,
                     int max_age_days = -1);
    ~LogFile();

    /** 追加写入；内部可按时间触发 flush */
    void Write(const char *data, int len);
    void Flush();
    /** 将当前日志文件重命名为 <path>.<YYYYMMDD-HHMMSS>[.<seq>]，重新打开新文件并清理过期归档。 */
    bool Roll();

    int64_t writtenbytes() const;
    const std::string &filepath() const { return filepath_; }

    /**
     * 清理同目录下属于 base_filepath 的归档日志（<basename>.YYYYMMDD-HHMMSS[.seq]）。
     * 不会删除活跃日志文件本身或无关文件。
     * @return 本次删除的归档文件数
     */
    static size_t PruneRotatedLogs(const std::string &base_filepath, int max_backup_files,
                                   int max_age_days, time_t now_sec = 0);

private:
    bool OpenCurrentFile();

    std::string filepath_;
    FILE *fp_;
    int64_t written_bytes_;
    time_t lastwrite_;
    time_t lastflush_;
    int max_backup_files_;
    int max_age_days_;
};
