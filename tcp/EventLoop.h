#pragma once

/**
 * @file EventLoop.h
 * @brief 事件循环：单线程 reactor 核心（epoll + 定时器 + 跨线程任务队列）
 *
 * 每个 IO 线程一个 EventLoop。线程里的顺序是：
 *   Loop -> epoll_wait -> Channel::HandleEvent -> DoToDoList
 *
 * 其它线程用 QueueOneFunc / RunOneFunc 把任务放进 to_do_list_，并写 eventfd 叫醒 epoll_wait。
 * 本线程正在执行队列任务时再次入队，同样写 eventfd，避免新任务一直等到 poll 超时。
 */

#include "common.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

class Epoller;
class TimerQueue;
class TimeStamp;

class EventLoop {
public:
    DISALLOW_COPY_AND_MOVE(EventLoop);
    EventLoop();
    ~EventLoop();

    /**
     * 阻塞运行：poll、处理 IO、执行 to_do_list_。
     * 调用前如果已经 Quit，直接返回。Loop 不会把这个标志清掉，
     * 这样线程对象析构时的 Quit 不会被入口处抹掉。
     */
    void Loop();
    /** 请求退出 Loop。其它线程调用时会写 eventfd，把卡在 epoll_wait 里的循环叫醒。 */
    void Quit();
    /**
     * 仅供信号处理函数调用。只写 eventfd 并置标志，不加锁、不分配。
     * 循环线程被打断时 Quit() 不会写 eventfd，所以信号路径必须走这里。
     */
    void NotifyQuitFromSignal();
    /** 信号触发的退出在循环线程里、真正离开 Loop 之前调用。 */
    void SetBeforeQuitHook(std::function<void()> cb);
    void UpdateChannel(Channel *ch);
    void DeleteChannel(Channel *ch);

    /** 定时器红黑树只在本 loop 线程改。其它线程调用会投递到本线程再插入。 */
    void RunAt(TimeStamp timestamp, std::function<void()> const &cb);
    void RunAfter(double wait_time, std::function<void()> const &cb);
    void RunEvery(double interval, std::function<void()> const &cb);

    /** 本轮 poll 结束后执行队列中的 functor */
    void DoToDoList();

    /**
     * 把任务放进 to_do_list_。
     * 其它线程，以及本线程正在执行队列任务时，都会写 eventfd。
     * 正在执行的那一轮已经把队列换走了，不叫醒的话新任务要等到下一次 poll 超时。
     */
    void QueueOneFunc(std::function<void()> fn);

    /** 本线程立即执行。其它线程则放进队列。 */
    void RunOneFunc(std::function<void()> fn);

    bool IsInLoopThread();
    /** 尚未执行的跨线程任务数。 */
    int TodoDepth();

    /** eventfd 可读。一次 8 字节读出把计数清掉，然后执行已经入队的任务。 */
    void HandleRead();

private:
    void ApplySignalQuit();
    std::unique_ptr<Epoller> poller_;
    std::vector<std::function<void()>> to_do_list_;
    std::mutex mutex_;

    /** 跨线程叫醒用的 eventfd。QueueOneFunc 和 Quit 都往这里写 1。 */
    int wakeup_fd_;
    std::unique_ptr<Channel> wakeup_channel_;

    /**
     * 只在本线程读写。为真表示正在执行 to_do_list_ 里的任务。
     * 这时本线程再入队要写 eventfd。其它线程不读这个标志，它们总是写 eventfd。
     */
    bool calling_functors_;
    std::atomic<bool> quit_;
    std::function<void()> before_quit_hook_;
    pid_t tid_;

    std::unique_ptr<TimerQueue> timer_queue_;
};
