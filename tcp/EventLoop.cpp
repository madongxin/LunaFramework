/**
 * @file EventLoop.cpp
 * @brief 事件循环：poll -> HandleEvent -> 跨线程任务；eventfd 用于唤醒
 */

#include "EventLoop.h"

#include "Channel.h"
#include "CurrentThread.h"
#include "Epoller.h"
#include "EventLoopMetrics.h"
#include "Logging.h"
#include "TimerQueue.h"
#include "TimeStamp.h"

#include <signal.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <chrono>
#include <utility>

namespace {
thread_local EventLoop *t_loopInThisThread = nullptr;
volatile sig_atomic_t g_signal_quit = 0;
/** 没有 fd 就绪时，最多隔这么久返回一次，用来看退出标志和定时器。 */
constexpr int kPollTimeoutMs = 1000;
}  // namespace

EventLoop::EventLoop()
    : calling_functors_(false)
    , quit_(false)
    , tid_(CurrentThread::tid()) {
    if (t_loopInThisThread) {
        LOG_FATAL << "Another EventLoop exists in this thread";
    } else {
        t_loopInThisThread = this;
    }
    poller_ = std::make_unique<Epoller>();
    timer_queue_ = std::make_unique<TimerQueue>(this);

    // 跨线程 QueueOneFunc 时 write eventfd，使 epoll_wait 返回并执行 DoToDoList
    wakeup_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    wakeup_channel_ = std::make_unique<Channel>(wakeup_fd_, this);
    wakeup_channel_->set_read_callback(std::bind(&EventLoop::HandleRead, this));
    wakeup_channel_->EnableRead();
    UpdateChannel(wakeup_channel_.get());
}

EventLoop::~EventLoop() {
    // Channel 析构不会自己从 epoll 摘除。先丢掉唤醒 Channel，再关闭 eventfd。
    // epoll fd 随 poller_ 稍后关闭，内核会一起清掉还登记着的事件。
    wakeup_channel_.reset();
    ::close(wakeup_fd_);
    t_loopInThisThread = nullptr;
}

void EventLoop::ApplySignalQuit() {
    if (!g_signal_quit)
        return;
    g_signal_quit = 0;
    if (before_quit_hook_)
        before_quit_hook_();
    quit_ = true;
}

void EventLoop::Loop() {
    // 不在入口清掉 quit_。析构线程可能在 Loop 真正开始前就调用了 Quit。
    while (!quit_) {
        ApplySignalQuit();
        if (quit_)
            break;
        using clock = std::chrono::steady_clock;
        const std::vector<Channel *> active = poller_->Poll(kPollTimeoutMs);
        // 只统计醒来后的事件派发与跨线程任务处理耗时，不把空闲 epoll_wait(1000ms) 算成卡顿尖峰
        const auto t0 = clock::now();
        for (Channel *ch : active)
            ch->HandleEvent();

        // 这一轮 IO 回调里入队的任务在这里执行。执行过程中再入队的，由 eventfd 拉起下一轮。
        DoToDoList();
        ApplySignalQuit();

        const auto t1 = clock::now();
        EventLoopMetrics::RecordTick(std::chrono::duration<double>(t1 - t0).count());
    }
}

void EventLoop::Quit() {
    quit_ = true;
    if (!IsInLoopThread()) {
        uint64_t one = 1;
        ssize_t n = ::write(wakeup_fd_, &one, sizeof(one));
        (void)n;
    }
}

void EventLoop::NotifyQuitFromSignal() {
    g_signal_quit = 1;
    if (wakeup_fd_ < 0)
        return;
    uint64_t one = 1;
    ssize_t n = ::write(wakeup_fd_, &one, sizeof(one));
    (void)n;
}

void EventLoop::SetBeforeQuitHook(std::function<void()> cb) { before_quit_hook_ = std::move(cb); }

void EventLoop::UpdateChannel(Channel *ch) { poller_->UpdateChannel(ch); }
void EventLoop::DeleteChannel(Channel *ch) { poller_->DeleteChannel(ch); }

void EventLoop::RunAt(TimeStamp timestamp, std::function<void()> const &cb) {
    if (!IsInLoopThread()) {
        QueueOneFunc([this, timestamp, cb]() { timer_queue_->AddTimer(timestamp, cb, 0.0); });
        return;
    }
    timer_queue_->AddTimer(timestamp, cb, 0.0);
}

void EventLoop::RunAfter(double wait_time, std::function<void()> const &cb) {
    RunAt(TimeStamp::AddTime(TimeStamp::Now(), wait_time), cb);
}

void EventLoop::RunEvery(double interval, std::function<void()> const &cb) {
    if (!IsInLoopThread()) {
        QueueOneFunc(
            [this, interval, cb]() { timer_queue_->AddTimer(TimeStamp::Now(), cb, interval); });
        return;
    }
    timer_queue_->AddTimer(TimeStamp::Now(), cb, interval);
}

void EventLoop::QueueOneFunc(std::function<void()> fn) {
    int depth = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        to_do_list_.push_back(std::move(fn));
        depth = static_cast<int>(to_do_list_.size());
    }
    EventLoopMetrics::RecordTodoDepth(depth);
    // calling_functors_ 只在本线程写。其它线程短路在前面，不会读它。
    if (!IsInLoopThread() || calling_functors_) {
        uint64_t one = 1;
        ssize_t n = ::write(wakeup_fd_, &one, sizeof(one));
        (void)n;
    }
}

void EventLoop::RunOneFunc(std::function<void()> fn) {
    if (IsInLoopThread())
        fn();
    else
        QueueOneFunc(std::move(fn));
}

bool EventLoop::IsInLoopThread() { return tid_ == CurrentThread::tid(); }

int EventLoop::TodoDepth() {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<int>(to_do_list_.size());
}

void EventLoop::DoToDoList() {
    std::vector<std::function<void()>> functors;
    calling_functors_ = true;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        functors.swap(to_do_list_);
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (auto &f : functors)
        f();
    const auto t1 = std::chrono::steady_clock::now();
    calling_functors_ = false;
    if (!functors.empty()) {
        EventLoopMetrics::RecordBatch(static_cast<int>(functors.size()),
                                      std::chrono::duration<double>(t1 - t0).count());
        EventLoopMetrics::RecordTodoDepth(0);
    }
}

void EventLoop::HandleRead() {
    // eventfd 的计数用一次 8 字节读出即可清掉。这里先跑已经入队的任务，
    // Loop 在所有 Channel 处理完之后还会再跑一遍，接住这批任务里新放进去的任务。
    uint64_t one = 0;
    ssize_t n = ::read(wakeup_fd_, &one, sizeof(one));
    (void)n;
    DoToDoList();
}
