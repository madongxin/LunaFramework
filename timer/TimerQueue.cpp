/**
 * @file TimerQueue.cpp
 * @brief timerfd 触发、到期 Timer 执行与周期任务重入队
 */

#include "Timer.h"
#include "TimeStamp.h"
#include "TimerQueue.h"

#include "Channel.h"
#include "EventLoop.h"
#include <cstring>
#include <sys/timerfd.h>
#include <assert.h>
#include <iostream>

TimerQueue::TimerQueue(EventLoop *loop)
    : loop_(loop) {
    CreateTimerfd();
    channel_ = std::make_unique<Channel>(timerfd_, loop_);
    channel_->set_read_callback(std::bind(&TimerQueue::HandleRead, this));
    channel_->EnableRead();
}

/** 创建 CLOCK_MONOTONIC 非阻塞 timerfd */
void TimerQueue::CreateTimerfd() {
    timerfd_ = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (timerfd_ < 0) {
        printf("TimerQueue::CreateTimerfd error");
    }
}

TimerQueue::~TimerQueue() {
    loop_->DeleteChannel(channel_.get());
    close(timerfd_);
    for (const auto &entry : timers_) {
        delete entry.second;
    }
}

/** drain timerfd，避免水平触发空转 */
void TimerQueue::ReadTimerFd() {
    uint64_t read_byte;
    ssize_t readn = ::read(timerfd_, &read_byte, sizeof(read_byte));
    if (readn != sizeof(read_byte)) {
        printf("TimerQueue::ReadTimerFd read error");
    }
}

/** 取出所有 expiration<=now 的 Timer，run，再 ResetTimers */
void TimerQueue::HandleRead() {
    ReadTimerFd();
    active_timers_.clear();

    auto end = timers_.lower_bound(Entry(TimeStamp::Now(), reinterpret_cast<Timer *>(UINTPTR_MAX)));
    active_timers_.insert(active_timers_.end(), timers_.begin(), end);

    timers_.erase(timers_.begin(), end);
    for (const auto &entry : active_timers_) {
        entry.second->run();
    }
    ResetTimers();
}

/** 必须在所属 EventLoop 线程调用；最早到期则重置 timerfd */
void TimerQueue::AddTimer(TimeStamp timestamp, std::function<void()> const &cb, double interval) {
    // timers_ 是 std::set，只能由所属 EventLoop 线程改。跨线程插入会在 erase 时 SIGSEGV。
    assert(loop_->IsInLoopThread());
    // 指针放进 timers_ 集合，由所属 EventLoop 线程 erase 时 delete。这里不能改成 unique_ptr。
    Timer *timer = new Timer(timestamp, cb, interval);

    if (Insert(timer)) {
        ResetTimerFd(timer);
    }
}

/** @return 是否成为新的队首（需立刻 ResetTimerFd） */
bool TimerQueue::Insert(Timer *timer) {
    bool reset_instantly = false;
    if (timers_.empty() || timer->expiration() < timers_.begin()->first) {
        reset_instantly = true;
    }
    timers_.emplace(std::move(Entry(timer->expiration(), timer)));
    return reset_instantly;
}

/** 周期任务重新 Insert；一次性 delete */
void TimerQueue::ResetTimers() {
    for (auto &entry : active_timers_) {
        if ((entry.second)->repeat()) {
            auto timer = entry.second;
            timer->ReStart(TimeStamp::Now());
            Insert(timer);
        } else {
            delete entry.second;
        }
    }

    if (!timers_.empty()) {
        ResetTimerFd(timers_.begin()->second);
    }
}

/** 按 timer->expiration 设置 itimerspec */
void TimerQueue::ResetTimerFd(Timer *timer) {
    struct itimerspec new_;
    struct itimerspec old_;
    memset(&new_, '\0', sizeof(new_));
    memset(&old_, '\0', sizeof(old_));

    int64_t micro_seconds_dif =
        timer->expiration().microseconds() - TimeStamp::Now().microseconds();
    if (micro_seconds_dif < 100) {
        micro_seconds_dif = 100;
    }

    new_.it_value.tv_sec = static_cast<time_t>(micro_seconds_dif / kMicrosecond2Second);
    new_.it_value.tv_nsec = static_cast<long>((micro_seconds_dif % kMicrosecond2Second) * 1000);
    int ret = ::timerfd_settime(timerfd_, 0, &new_, &old_);

    assert(ret != -1);
    (void)ret;
}
