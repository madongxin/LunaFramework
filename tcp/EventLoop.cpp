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
    quit_ = false;
    while (!quit_) {
        ApplySignalQuit();
        if (quit_)
            break;
        using clock = std::chrono::steady_clock;
        const auto t0 = clock::now();

        const std::vector<Channel *> active = poller_->Poll(1000);
        for (Channel *ch : active)
            ch->HandleEvent();

        DoToDoList();  // 含 TimerQueue 投递的任务、TcpServer 跨线程关闭等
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
    if (!IsInLoopThread()) {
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
    uint64_t one = 0;
    ssize_t n = ::read(wakeup_fd_, &one, sizeof(one));
    (void)n;
    DoToDoList();
}
