/**
 * @file AsyncLogging.cpp
 * @brief 异步日志后端：前端 Append 入 current_，后端 ThreadFunc 刷盘、滚动归档与清理
 *
 * 双缓冲：写满 current_ 则与 next_ 交换并 notify；Stop 时加锁置位、立刻唤醒并 join 刷尽余量。
 */
#include "AsyncLogging.h"
#include "LogEnvConfig.h"
#include "LogFile.h"

#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <vector>

AsyncLogging::AsyncLogging(const char *filepath, int64_t max_file_bytes, int max_backup_files,
                           int max_age_days)
    : running_(false)
    , echo_stderr_(StderrEchoEnabledFromEnv())
    , filepath_(filepath ? filepath : "")
    , max_file_bytes_(max_file_bytes > 0 ? max_file_bytes : LogMaxFileBytesFromEnv())
    , max_backup_files_(max_backup_files)
    , max_age_days_(max_age_days)
    , latch_(1) {
    current_ = std::make_unique<Buffer>();
    next_ = std::make_unique<Buffer>();
}

AsyncLogging::~AsyncLogging() {
    if (running_) {
        Stop();
    }
}

/** 起后端线程并 latch_ 等到 ThreadFunc 就绪 */
void AsyncLogging::Start() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = true;
    }
    thread_ = std::thread(std::bind(&AsyncLogging::ThreadFunc, this));

    // 等待线程启动完成。
    latch_.wait();
}

/** 置 running_=false、notify、join */
void AsyncLogging::Stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_)
            return;
        running_ = false;
    }
    cv_.notify_one();
    if (thread_.joinable())
        thread_.join();
}

void AsyncLogging::Flush() {
    fflush(stdout);
    fflush(stderr);
    cv_.notify_one();
}

/** 前端线程调用：写入 current_；满则交换并唤醒后端 */
void AsyncLogging::Append(const char *data, int len) {
    if (echo_stderr_ && data && len > 0) {
        fwrite(data, 1, static_cast<size_t>(len), stderr);
        fflush(stderr);
    }
    std::unique_lock<std::mutex> lock(mutex_);
    if (current_->avail() >= len) {
        current_->append(data, len);
    } else {
        buffers_.push_back(std::move(current_));
        if (next_) {
            current_ = std::move(next_);
        } else {
            current_ = std::make_unique<Buffer>();
        }
        current_->append(data, len);
    }
    cv_.notify_one();
}

/** 后端：等缓冲、写 LogFile、按阈值 Roll 并回收 Buffer 到空闲池 */
void AsyncLogging::ThreadFunc() {
    latch_.notify();

    std::unique_ptr<Buffer> new_current = std::make_unique<Buffer>();
    std::unique_ptr<Buffer> new_next = std::make_unique<Buffer>();

    const char *fp = filepath_.empty() ? nullptr : filepath_.c_str();
    std::unique_ptr<LogFile> logfile =
        std::make_unique<LogFile>(fp, max_backup_files_, max_age_days_);

    new_current->bzero();
    new_next->bzero();

    std::vector<std::unique_ptr<Buffer>> active_buffers;

    while (true) {
        bool should_continue = true;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (buffers_.empty() && running_) {
                cv_.wait_for(lock, std::chrono::milliseconds(static_cast<int>(BufferWriteTimeout * 1000)),
                             [this] { return !running_ || !buffers_.empty(); });
            }
            should_continue = running_;
            buffers_.push_back(std::move(current_));
            active_buffers.swap(buffers_);

            current_ = std::move(new_current);
            if (!next_) {
                next_ = std::move(new_next);
            }
        }

        for (const auto &buffer : active_buffers) {
            if (buffer && buffer->len() > 0) {
                logfile->Write(buffer->data(), buffer->len());
            }
        }

        if (logfile->writtenbytes() >= max_file_bytes_) {
            logfile->Roll();
        }

        if (active_buffers.size() > 2) {
            active_buffers.resize(2);
        }

        if (!new_current && !active_buffers.empty()) {
            new_current = std::move(active_buffers.back());
            active_buffers.pop_back();
            new_current->bzero();
        }
        if (!new_next && !active_buffers.empty()) {
            new_next = std::move(active_buffers.back());
            active_buffers.pop_back();
            new_next->bzero();
        }

        active_buffers.clear();
        if (!should_continue)
            break;
    }
    logfile->Flush();
}
