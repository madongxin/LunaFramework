#pragma once

/**
 * @file Channel.h
 * @brief 封装一个 fd 在 epoll 中的兴趣事件与回调（Reactor 模式中的「事件处理器」）
 *
 * Channel 不做具体 IO，只保存这个 fd 关心的事件和读/写回调。
 * epoll 返回后由 Epoller 调用 SetReadyEvents，再由 HandleEvent 分发回调。
 *
 * 当前监听和连接都用水平触发。EnableET 还留着，没有调用方。
 * Tie 在回调执行期间持有 TcpConnection 的 shared_ptr。对象已经销毁时，这次事件直接丢掉。
 */

#include "common.h"

#include <functional>
#include <memory>

class EventLoop;

class Channel {
public:
    DISALLOW_COPY_AND_MOVE(Channel);
    Channel(int fd, EventLoop *loop);
    ~Channel();

    void HandleEvent() const;
    void HandleEventWithGuard() const;

    void EnableRead();
    void DisableRead();
    void EnableWrite();
    void DisableWrite();
    /** 清掉全部兴趣事件；未入 epoll 时只改本地 listen_events_，避免误 ADD。 */
    void DisableAll();
    void EnableET();
    bool IsReading() const;

    int fd() const;
    short listen_events() const;
    short ready_events() const;
    bool IsWriting() const;

    bool IsInEpoll() const;
    void SetInEpoll(bool in = true);

    void SetReadyEvents(int ev);
    void set_read_callback(std::function<void()> callback);
    void set_write_callback(std::function<void()> callback);

    void Tie(const std::shared_ptr<void> &ptr);

private:
    int fd_;
    EventLoop *loop_;

    short listen_events_;
    short ready_events_;
    bool in_epoll_{false};
    std::function<void()> read_callback_;
    std::function<void()> write_callback_;

    bool tied_;
    std::weak_ptr<void> tie_;
};
