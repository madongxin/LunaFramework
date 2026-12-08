#pragma once

/**
 * @file AsyncLogging.h
 * @brief 双缓冲异步日志：前台 Append，后台线程批量写 LogFile 并按体积滚动/清理
 *
 * current_/next_ 交换；满缓冲进 buffers_，ThreadFunc 唤醒后落盘。
 * 与 Logger::setOutput 对接后，业务线程不阻塞在 fwrite。
 */

#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "Latch.h"
#include "Logging.h"

static const double BufferWriteTimeout = 3.0;
static const int64_t FileMaximumSize = 128 * 1024 * 1024;

class AsyncLogging {
public:
    typedef FixedBuffer<FixedLargeBuffferSize> Buffer;

    /**
     * @param filepath 日志文件路径；空则用默认命名
     * @param max_file_bytes 滚动阈值字节数；<=0 读 LUNASERVER_LOG_MAX_FILE_MB（默认 128 MiB）
     * @param max_backup_files 保留归档份数；<0 读 LUNASERVER_LOG_MAX_FILES（默认 14）
     * @param max_age_days 归档最长保留天数；<0 读 LUNASERVER_LOG_MAX_AGE_DAYS（默认 14）
     */
    explicit AsyncLogging(const char *filepath = nullptr, int64_t max_file_bytes = 0,
                          int max_backup_files = -1, int max_age_days = -1);
    ~AsyncLogging();

    void Stop();
    /** 启动后台线程；Latch 等待线程就绪 */
    void Start();

    /** 前台：把一行日志追加进 current_（可能交换缓冲并 notify） */
    void Append(const char *data, int len);
    /** 请求尽快刷盘 */
    void Flush();
    /** 后台循环：取满缓冲 → 写文件 → 按阈值滚动并清理过期归档 */
    void ThreadFunc();

private:
    bool running_;
    bool echo_stderr_;
    std::string filepath_;
    int64_t max_file_bytes_;
    int max_backup_files_;
    int max_age_days_;
    std::mutex mutex_;
    std::condition_variable cv_;
    Latch latch_;
    std::thread thread_;

    std::unique_ptr<Buffer> current_;
    std::unique_ptr<Buffer> next_;
    std::vector<std::unique_ptr<Buffer>> buffers_;
};
