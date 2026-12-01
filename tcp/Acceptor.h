#pragma once

/**
 * @file Acceptor.h
 * @brief 监听套接字：create、bind、listen，再在主 EventLoop 上 accept
 *
 * listenfd 可读时调用 AcceptConnection，经 new_connection_callback_
 * 把客户端 fd 交给 TcpServer::HandleNewConnection。
 * 监听是水平触发，一次唤醒接受一条。队列里还有连接时，epoll 会再次报告可读。
 */

#include "common.h"

#include <memory>
#include <functional>

class EventLoop;
class Channel;

class Acceptor {
public:
    DISALLOW_COPY_AND_MOVE(Acceptor);
    Acceptor(EventLoop *loop, const char *ip, const int port);
    ~Acceptor();

    void set_newconnection_callback(std::function<void(int)> callback);

    void Create();
    void Bind(const char *ip, const int port);
    void Listen();
    void AcceptConnection();

    /** 去掉 listenfd 的读兴趣，不再 accept。已经建立的连接继续由各自的 EventLoop 处理。 */
    void PauseListening();

private:
    EventLoop *loop_;
    int listenfd_;
    std::unique_ptr<Channel> channel_;
    std::function<void(int)> new_connection_callback_;
};
