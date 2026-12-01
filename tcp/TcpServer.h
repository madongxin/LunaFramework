#pragma once

/**
 * @file TcpServer.h
 * @brief TCP 服务入口：Reactor 多线程模型（主从 EventLoop）
 *
 * =============================================================================
 * 模块架构（自上而下）
 * =============================================================================
 *
 *   TcpServer
 *     ├── Acceptor          主 reactor 上 listen，accept 新 fd
 *     ├── EventLoopThreadPool  N 个子 reactor（IO 线程）
 *     └── connectionsMap_   conn id -> TcpConnection（主线程维护表）
 *
 *   每个 TcpConnection
 *     ├── Channel           把 connfd 注册到所属 EventLoop 的 epoll
 *     ├── Buffer read_buf_  读缓冲
 *     ├── Buffer send_buf_  写缓冲（写不完时 EPOLLOUT 继续写）
 *     └── 回调 on_message_ / on_close_ / on_connect_
 *
 *   EventLoop（每线程一个）
 *     ├── Epoller           epoll_wait
 *     ├── Channel 列表      通过 UpdateChannel 增删改
 *     ├── eventfd 唤醒      跨线程 QueueOneFunc
 *     └── TimerQueue        RunEvery / RunAfter（HTTP 定时器等）
 *
 * =============================================================================
 * 典型流程
 * =============================================================================
 *
 * 【启动】
 *   TcpServer(loop, ip, port) -> Acceptor 已 bind/listen 并挂到主 loop
 *   Start() -> 仅 thread_pool_->start() 起子 IO 线程
 *   主循环由调用方 loop.Loop() 驱动（accept 仍在主 reactor）
 *
 * 【新连接】
 *   listenfd 可读 -> Acceptor::AcceptConnection -> accept4 一次取一条
 *   -> HandleNewConnection(fd)
 *        -> nextloop() 轮询选一个子 reactor
 *        -> new TcpConnection(sub_loop, fd, id)
 *        -> connectionsMap_[conn_id]=conn
 *        -> 子 reactor RunOneFunc(ConnectionEstablished)
 *        -> 先 Tie，再 on_connect_。连接仍是 Connected 才 EnableRead
 *          （水平触发，不注册 EPOLLET）
 *
 * 【收数据】（以 GameTcpGateway 为例）
 *   connfd 可读 -> TcpConnection::HandleMessage
 *        -> ReadNonBlocking -> read_buf_
 *        -> on_message_(conn)  // 业务层拆包、处理、Send 响应
 *
 * 【发数据】
 *   Send() -> 先 write；若 EAGAIN 或未写完 -> append send_buf_ + EnableWrite
 *   EPOLLOUT -> HandleWrite -> WriteNonBlocking
 *
 * 【关闭】
 *   read==0 或错误 -> HandleClose -> on_close_
 *   -> HandleClose 投递到主 loop -> HandleCloseInLoop 从 map 删除
 *   -> 子 loop QueueOneFunc(ConnectionDestructor) -> DeleteChannel
 *
 * =============================================================================
 * 设计要点
 * =============================================================================
 * - 主 reactor 做 accept 和连接表。connectionsMap_ 只在主 reactor 线程改
 * - 一条连接固定在一个子 EventLoop 上。epoll 注册、IO、Channel 摘除都在那个线程
 * - 关闭时 HandleClose 投递到主 loop 删 map，再投递子 loop 做 ConnectionDestructor
 * - 套接字非阻塞，兴趣是水平触发。读侧仍要读到 EAGAIN，一次唤醒可能有多段数据
 * - 不用 EPOLLET。write 返回 EAGAIN 之后、注册 EPOLLOUT 之前如果窗口又打开，
 *   边缘触发不会再通知，发送缓冲里的字节会留到连接关闭
 * - Channel::Tie 在回调期间持有 TcpConnection
 */

#include "common.h"
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <vector>

class EventLoop;
class TcpConnection;
class Acceptor;
class EventLoopThreadPool;
class InetAddress;

class TcpServer {
public:
    DISALLOW_COPY_AND_MOVE(TcpServer);
    TcpServer(EventLoop *loop, const char *ip, const int port);
    ~TcpServer();

    /**
     * 启动子 IO 线程池（不进入 Loop）。
     * listen 已在构造时完成；调用方随后应对同一 main_reactor_ 执行 Loop()。
     */
    void Start();

    void set_connection_callback(
        std::function<void(const std::shared_ptr<TcpConnection> &)> fn);
    void
    set_message_callback(std::function<void(const std::shared_ptr<TcpConnection> &)> fn);
    /** 连接从 map 移除前调用。在主 reactor 线程。 */
    void
    set_disconnect_callback(std::function<void(const std::shared_ptr<TcpConnection> &)> fn);

    /** 任意线程上的关闭入口。转到主 reactor 再改 connectionsMap_。 */
    void HandleClose(const std::shared_ptr<TcpConnection> &);
    void HandleCloseInLoop(const std::shared_ptr<TcpConnection> &);

    /** Acceptor 回调：为新 fd 创建 TcpConnection，并把它的建立过程投到子 reactor。 */
    void HandleNewConnection(int fd);

    /** 设置子 EventLoop 数量（0 表示仅主 reactor 处理 IO，本项目中通常 >0） */
    void SetThreadNums(int thread_nums);

    /** 停止 accept 新连接（须在持有 main_reactor_ 的线程或经 Queue 调用） */
    void StopAccepting();

    EventLoop *main_loop() const { return main_reactor_; }

private:
    EventLoop *main_reactor_;
    /** 进程内单调递增，绝不回绕到小整数复用 */
    uint64_t next_conn_id_;

    std::unique_ptr<EventLoopThreadPool> thread_pool_;
    std::unique_ptr<Acceptor> acceptor_;
    /** 按 conn id 索引，避免 accept 复用 fd 时误删新连接 */
    std::map<uint64_t, std::shared_ptr<TcpConnection>> connectionsMap_;

    std::function<void(const std::shared_ptr<TcpConnection> &)> on_connect_;
    std::function<void(const std::shared_ptr<TcpConnection> &)> on_message_;
    std::function<void(const std::shared_ptr<TcpConnection> &)> on_disconnect_;
};
