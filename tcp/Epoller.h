#pragma once

/**
 * @file Epoller.h
 * @brief epoll 封装：注册 Channel，等待就绪事件
 *
 * epoll_event.data.ptr 保存 Channel*。Poll 把本次就绪的事件写回对应 Channel。
 * 一次最多取回 1000 个；没取到的 fd 留到下一次 epoll_wait。
 */

#include "common.h"

#include <vector>
#include <sys/epoll.h>

class Channel;

class Epoller {
public:
    DISALLOW_COPY_AND_MOVE(Epoller);

    Epoller();
    ~Epoller();

    void UpdateChannel(Channel *ch) const;
    void DeleteChannel(Channel *ch) const;

    /**
     * 等待就绪事件。timeout_ms 为 -1 时一直等到有事件。
     * EventLoop 传入 1000，所以没有 fd 和唤醒时，大约每秒返回一次。
     */
    std::vector<Channel *> Poll(long timeout_ms = -1) const;

private:
    int fd_;
    /** epoll_wait 的输出数组。Poll 会改写它；Epoller 自己没有别的可变成员。 */
    struct epoll_event *events_;
};
