/**
 * @file Epoller.cpp
 * @brief epoll_create1 / epoll_ctl / epoll_wait 封装
 */

#include "Epoller.h"
#include "Channel.h"
#include "Logging.h"
#include <sys/epoll.h>
#include <unistd.h>
#include <cstring>

constexpr int kMaxEvents = 1000;

Epoller::Epoller() {
    fd_ = epoll_create1(0);
    // 这是数组，析构里先 close(fd_) 再 delete[]。不要换成单个对象的 unique_ptr。
    events_ = new epoll_event[kMaxEvents];
    std::memset(events_, 0, sizeof(*events_) * kMaxEvents);
}

Epoller::~Epoller() {
    if (fd_ != -1)
        ::close(fd_);
    delete[] events_;
}

std::vector<Channel *> Epoller::Poll(long timeout_ms) const {
    std::vector<Channel *> active_channels;
    int nfds = epoll_wait(fd_, events_, kMaxEvents, static_cast<int>(timeout_ms));
    // 被信号打断时 nfds 为 -1，这一轮没有 Channel。perror 的原文要保留。
    // Loop 在 poll 返回之后会再看一次信号退出标志。
    if (nfds == -1)
        perror("epoll wait error");
    for (int i = 0; i < nfds; ++i) {
        Channel *ch = static_cast<Channel *>(events_[i].data.ptr);
        ch->SetReadyEvents(events_[i].events);
        active_channels.emplace_back(ch);
    }
    return active_channels;
}

void Epoller::UpdateChannel(Channel *ch) const {
    int sockfd = ch->fd();
    struct epoll_event ev {};
    ev.data.ptr = ch;
    ev.events = ch->listen_events();
    if (!ch->IsInEpoll()) {
        if (epoll_ctl(fd_, EPOLL_CTL_ADD, sockfd, &ev) == -1) {
            LOG_ERROR << "Epoller::UpdateChannel epoll_ctl_add failed";
            return;
        }
        ch->SetInEpoll(true);
        return;
    }
    if (epoll_ctl(fd_, EPOLL_CTL_MOD, sockfd, &ev) == -1)
        LOG_ERROR << "Epoller::UpdateChannel epoll_ctl_mod failed";
}

void Epoller::DeleteChannel(Channel *ch) const {
    // 没注册过就直接返回。对不在集合里的 fd 做 DEL 会失败，并打出错误日志。
    if (!ch->IsInEpoll())
        return;
    int sockfd = ch->fd();
    if (epoll_ctl(fd_, EPOLL_CTL_DEL, sockfd, nullptr) == -1)
        LOG_ERROR << "Epoller::DeleteChannel epoll_ctl_del failed";
    ch->SetInEpoll(false);
}
