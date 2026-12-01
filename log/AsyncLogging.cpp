/**
 * @file AsyncLogging.cpp
 * @brief 异步日志后端：前端 Append 入 current_，后端 ThreadFunc 刷盘
 *
 * 双缓冲：写满 current_ 则与 next_ 交换并 notify；Stop 时 join 刷尽余量。
 */
#include "AsyncLogging.h"
#include "LogFile.h"

#include <cstdio>
#include <vector>
#include <memory>
#include <chrono>
#include <functional>

AsyncLogging::AsyncLogging(const char *filepath)
    : running_(false)
    , filepath_(filepath)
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
    running_ = true;
    thread_ = std::thread(std::bind(&AsyncLogging::ThreadFunc, this));

    // 等待线程启动完成。
    latch_.wait();
}

/** 置 running_=false、notify、join */
void AsyncLogging::Stop() {
    running_ = false;
    // 唤醒后端线程
    cv_.notify_one();
    thread_.join();
}

void AsyncLogging::Flush() {
    fflush(stdout);
    fflush(stderr);
}

/** 前端线程调用：写入 current_；满则交换并唤醒后端 */
void AsyncLogging::Append(const char *data, int len) {
    if (data && len > 0) {
        fwrite(data, 1, static_cast<size_t>(len), stderr);
        fflush(stderr);
    }
    std::unique_lock<std::mutex> lock(mutex_);
    if (current_->avail() >= len) {
        current_->append(data, len);
    } else {
        // 如果当前缓存没有空间，就将当前缓存放入到已满列表中
        buffers_.push_back(std::move(current_));
        if (next_) {  // 如果预备缓冲区未被使用，则
            current_ = std::move(next_);
        } else {
            current_ = std::make_unique<Buffer>();
        }
        // 向新的缓冲区写入信息。
        current_->append(data, len);
    }
    // 唤醒后端线程
    cv_.notify_one();
}

/** 后端：等缓冲、写 LogFile、回收 Buffer 到空闲池 */
void AsyncLogging::ThreadFunc() {
    // 创建成功，提醒主线程
    latch_.notify();

    std::unique_ptr<Buffer> new_current = std::make_unique<Buffer>();
    std::unique_ptr<Buffer> new_next = std::make_unique<Buffer>();

    std::unique_ptr<LogFile> logfile = std::make_unique<LogFile>(filepath_);

    new_current->bzero();
    new_next->bzero();

    std::vector<std::unique_ptr<Buffer>> active_buffers;

    while (running_) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (buffers_.empty()) {
            // 如果已满缓冲区还没有，则等待片刻
            cv_.wait_until(lock,
                           std::chrono::system_clock::now() +
                               BufferWriteTimeout * std::chrono::milliseconds(1000),
                           [] { return false; });
        }

        // 直接将当前的缓冲区加入到已满缓冲区中，
        buffers_.push_back(std::move(current_));
        active_buffers.swap(buffers_);

        current_ = std::move(new_current);

        if (!next_) {
            next_ = std::move(new_next);
        }

        // 写入日志文件（控制台已在 Append 时输出，此处仅落盘）
        for (const auto &buffer : active_buffers) {
            logfile->Write(buffer->data(), buffer->len());
        }

        if (logfile->writtenbytes() >= FileMaximumSize) {
            // 指向一个新的
            logfile = std::make_unique<LogFile>(filepath_);
        }

        if (active_buffers.size() > 2) {
            // 留两个，用于后续
            active_buffers.resize(2);
        }

        if (!new_current) {
            new_current = std::move(active_buffers.back());
            active_buffers.pop_back();
            new_current->bzero();
        }
        if (!new_next) {
            new_next = std::move(active_buffers.back());
            active_buffers.pop_back();
            new_next->bzero();
        }

        active_buffers.clear();
    }
}