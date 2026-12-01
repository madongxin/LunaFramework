#pragma once

/**
 * @file EventLoopThreadPool.h
 * @brief IO 线程池。主 reactor 负责 accept，新连接按轮询分给子 EventLoop。
 *
 * 没有子线程时，nextloop 返回主 reactor，连接就在 accept 那个线程上做 IO。
 * next_ 只在主 reactor 线程改，没有另外加锁。
 */

#include "common.h"

#include <memory>
#include <thread>
#include <vector>

class EventLoop;
class EventLoopThread;

class EventLoopThreadPool {
public:
    DISALLOW_COPY_AND_MOVE(EventLoopThreadPool);
    EventLoopThreadPool(EventLoop *loop);
    ~EventLoopThreadPool();

    void SetThreadNums(int thread_nums);
    /** 拉起 thread_nums_ 个子线程。只应调用一次，再次调用会再起一批线程。 */
    void start();

    /** 轮询返回下一个子 loop。没有子线程时返回主 reactor。只在主 reactor 线程调用。 */
    EventLoop *nextloop();

private:
    EventLoop *main_reactor_;
    std::vector<std::unique_ptr<EventLoopThread>> threads_;
    std::vector<EventLoop *> loops_;
    int thread_nums_;
    int next_;
};
