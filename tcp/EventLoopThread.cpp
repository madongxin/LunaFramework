/**
 * @file EventLoopThread.cpp
 * @brief 子线程创建 EventLoop 并 Loop。StartLoop 用条件变量把指针交回调用线程。
 */

#include "EventLoopThread.h"
#include "EventLoop.h"
#include <mutex>
#include <thread>

EventLoopThread::EventLoopThread()
    : loop_(nullptr) {}

EventLoopThread::~EventLoopThread() {
    if (!thread_.joinable())
        return;
    {
        // 持锁调用 Quit，避免和 ThreadFunc 里把 loop_ 置空、随后销毁栈上 EventLoop 的窗口重叠。
        std::lock_guard<std::mutex> lock(mutex_);
        if (loop_ != nullptr)
            loop_->Quit();
    }
    thread_.join();
}

EventLoop *EventLoopThread::StartLoop() {
    thread_ = std::thread(std::bind(&EventLoopThread::ThreadFunc, this));

    EventLoop *loop = nullptr;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        while (loop_ == nullptr)
            cv_.wait(lock);
        loop = loop_;
    }
    return loop;
}

void EventLoopThread::ThreadFunc() {
    EventLoop loop;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        loop_ = &loop;
        cv_.notify_one();
    }

    loop.Loop();

    {
        // 先把指针清掉再离开函数。离开函数时栈上的 EventLoop 才析构。
        std::unique_lock<std::mutex> lock(mutex_);
        loop_ = nullptr;
    }
}
