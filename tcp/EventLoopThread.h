#pragma once

/**
 * @file EventLoopThread.h
 * @brief 一个后台线程运行一个 EventLoop，给 IO 线程池里的单个 worker 用
 *
 * StartLoop 会等到子线程把 EventLoop 建好再返回指针。
 * 析构时请求该循环退出并 join。线程还在跑就销毁 std::thread，进程会被终止。
 */

#include "common.h"

#include <mutex>
#include <thread>
#include <condition_variable>

class EventLoop;

class EventLoopThread {
public:
    DISALLOW_COPY_AND_MOVE(EventLoopThread)
    EventLoopThread();
    ~EventLoopThread();

    /** 启动线程，阻塞到子线程创建好 EventLoop，然后返回那个指针。 */
    EventLoop *StartLoop();

private:
    void ThreadFunc();

    EventLoop *loop_;
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable cv_;
};
