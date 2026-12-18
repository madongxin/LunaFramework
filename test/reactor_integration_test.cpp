/**
 * 阶段 0：socketpair 集成测试 — EPOLLOUT 关闭、发送队列上限、关闭清理
 */
#include "Buffer.h"
#include "EventLoop.h"
#include "ServerStats.h"
#include "TcpConnection.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <chrono>
#include <iostream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>

namespace {

int g_fail = 0;
void Expect(bool cond, const char *msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        ++g_fail;
    } else {
        std::cout << "OK: " << msg << "\n";
    }
}

bool MakeNonBlockingPair(int fds[2]) {
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
        return false;
    for (int i = 0; i < 2; ++i) {
        int flags = ::fcntl(fds[i], F_GETFL, 0);
        if (flags < 0 || ::fcntl(fds[i], F_SETFL, flags | O_NONBLOCK) < 0)
            return false;
    }
    return true;
}

void TestConnIdWidth() {
    int fds[2];
    Expect(MakeNonBlockingPair(fds), "socketpair id");
    EventLoop loop;
    const uint64_t big_id = 1000003ull;
    auto conn = std::make_shared<TcpConnection>(&loop, fds[0], big_id);
    conn->set_close_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->set_message_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->ConnectionEstablished();
    Expect(conn->id() == big_id, "uint64 connection id preserved");
    Expect(sizeof(conn->id()) == 8, "id width 8");
    conn->HandleClose();
    conn->ConnectionDestructor();
    ::close(fds[1]);
}

void TestCleanupOnClose() {
    int fds[2];
    Expect(MakeNonBlockingPair(fds), "socketpair cleanup");
    EventLoop loop;
    auto conn = std::make_shared<TcpConnection>(&loop, fds[0], 3);
    conn->set_close_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->set_message_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->ConnectionEstablished();
    conn->proto_stream().assign("pending-half");
    conn->HandleClose();
    Expect(conn->state() == TcpConnection::Disconected, "disconnected");
    Expect(conn->proto_stream().empty(), "stream cleared on close");
    conn->ConnectionDestructor();
    ::close(fds[1]);
}

void TestSendQueueLimitCloses() {
    int fds[2];
    Expect(MakeNonBlockingPair(fds), "socketpair bp");
    EventLoop loop;
    auto conn = std::make_shared<TcpConnection>(&loop, fds[0], 2);
    bool closed = false;
    conn->set_close_callback([&](const std::shared_ptr<TcpConnection> &c) {
        if (c->force_closed_for_backpressure())
            closed = true;
    });
    conn->set_message_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->ConnectionEstablished();
    conn->set_max_send_buf_bytes(4096);
    int snd = 1024;
    setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &snd, sizeof(snd));

    for (int i = 0; i < 64; ++i) {
        if (conn->state() != TcpConnection::Connected)
            break;
        conn->Send(std::string(2048, 'B'));
    }
    Expect(closed || conn->force_closed_for_backpressure(),
           "slow peer closed by send queue limit");
    if (conn->state() != TcpConnection::Disconected)
        conn->HandleClose();
    conn->ConnectionDestructor();
    ::close(fds[1]);
}

void TestDisableWriteAfterDrain() {
    int fds[2];
    Expect(MakeNonBlockingPair(fds), "socketpair drain");
    EventLoop loop;
    auto conn = std::make_shared<TcpConnection>(&loop, fds[0], 1);
    conn->set_close_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->set_message_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->ConnectionEstablished();

    int snd = 4 * 1024;
    setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &snd, sizeof(snd));
    conn->set_max_send_buf_bytes(1024 * 1024);
    conn->Send(std::string(64 * 1024, 'A'));
    Expect(conn->IsWriting() || conn->send_buf()->readablebytes() == 0,
           "EnableWrite when kernel buffer fills");

    char tmp[4096];
    for (int round = 0; round < 256; ++round) {
        // 先读对端，再写剩余
        for (;;) {
            ssize_t n = ::read(fds[1], tmp, sizeof(tmp));
            if (n > 0)
                continue;
            break;  // EAGAIN / EOF
        }
        if (conn->send_buf()->readablebytes() == 0)
            break;
        conn->Write();
    }

    Expect(conn->send_buf()->readablebytes() == 0, "send queue drained");
    Expect(!conn->IsWriting(), "DisableWrite after drain");

    conn->HandleClose();
    conn->ConnectionDestructor();
    ::close(fds[1]);
}

void TestLatestMoveSendsWhenIdle() {
    int fds[2];
    Expect(MakeNonBlockingPair(fds), "socketpair latest idle");
    EventLoop loop;
    auto conn = std::make_shared<TcpConnection>(&loop, fds[0], 12);
    conn->set_close_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->set_message_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->ConnectionEstablished();
    const std::string frame(32, 'm');
    Expect(conn->TrySendLatestMove(frame), "idle latest move accepted");
    char tmp[64];
    const ssize_t n = ::read(fds[1], tmp, sizeof(tmp));
    Expect(n == static_cast<ssize_t>(frame.size()), "idle latest move reached peer");
    Expect(conn->send_buf()->readablebytes() == 0, "idle latest move not held");
    conn->HandleClose();
    conn->ConnectionDestructor();
    ::close(fds[1]);
}

// 使用真实回环 TCP，检查内核合包开关与接收字节流，不依赖 recv 调用次数。
void TestSmallPushWindow() {
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    if (listener < 0 || ::bind(listener, reinterpret_cast<sockaddr *>(&addr), len) ||
        ::listen(listener, 1) || ::getsockname(listener, reinterpret_cast<sockaddr *>(&addr), &len)) {
        Expect(false, "small push loopback listener");
        if (listener >= 0) ::close(listener);
        return;
    }
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0 || (::connect(fd, reinterpret_cast<sockaddr *>(&addr), len) && errno != EINPROGRESS)) {
        Expect(false, "small push connect");
        ::close(listener);
        if (fd >= 0) ::close(fd);
        return;
    }
    const int peer = ::accept(listener, nullptr, nullptr);
    ::close(listener);
    if (peer < 0) {
        Expect(false, "small push accept");
        ::close(fd);
        return;
    }
    timeval timeout{1, 0};
    ::setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    EventLoop loop;
    auto conn = std::make_shared<TcpConnection>(&loop, fd, 71);
    conn->set_close_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->set_message_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->ConnectionEstablished();
    auto cork = [fd] {
        int flag = -1;
        socklen_t n = sizeof(flag);
        return ::getsockopt(fd, IPPROTO_TCP, TCP_CORK, &flag, &n) ? -1 : flag;
    };
    const std::string a("\0\0\0\1A", 5), b("\0\0\0\1B", 5), ctrl("\0\0\0\1C", 5);
    const char *key = "LUNASERVER_PUSH_BATCH_SMALL";
    const bool had = std::getenv(key) != nullptr;
    const std::string prior = had ? std::getenv(key) : "";
    ::unsetenv(key);
    Expect(conn->TrySendSmallPush(a) && cork() == 0, "default off");
    ::setenv(key, "1", 1);
    Expect(conn->TrySendSmallPush(a) && conn->TrySendSmallPush(b) && cork() == 1,
           "two ordinary pushes share one window");
    const auto rc = conn->TrySendControl(ctrl);
    Expect((rc == TcpConnection::WrittenDirect || rc == TcpConnection::Buffered) && cork() == 0,
           "control immediately flushes");
    Expect(conn->TrySendSmallPush(b) && cork() == 1, "next group");
    loop.RunAfter(0.03, [&] { loop.Quit(); });
    loop.Loop();
    Expect(cork() == 0, "timer flushes without a subsequent write");
    const std::string expected = a + a + b + ctrl + b;
    std::string got(expected.size(), '\0');
    const auto n = ::recv(peer, got.data(), got.size(), MSG_WAITALL);
    Expect(n == static_cast<ssize_t>(expected.size()) && got == expected, "framing and FIFO");
    if (had) ::setenv(key, prior.c_str(), 1);
    else ::unsetenv(key);
    conn->HandleClose();
    conn->ConnectionDestructor();
    ::close(peer);
}

void TestLatestMoveHeldWhileKernelBusy() {
    int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    Expect(lfd >= 0, "tcp listen");
    int yes = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    Expect(::bind(lfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0, "bind");
    Expect(::listen(lfd, 1) == 0, "listen");
    socklen_t alen = sizeof(addr);
    Expect(::getsockname(lfd, reinterpret_cast<sockaddr *>(&addr), &alen) == 0, "getsockname");

    int cfd = ::socket(AF_INET, SOCK_STREAM, 0);
    Expect(cfd >= 0, "tcp client");
    Expect(::connect(cfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0, "connect");
    int afd = ::accept(lfd, nullptr, nullptr);
    Expect(afd >= 0, "accept");
    int flags = ::fcntl(cfd, F_GETFL, 0);
    ::fcntl(cfd, F_SETFL, flags | O_NONBLOCK);
    flags = ::fcntl(afd, F_GETFL, 0);
    ::fcntl(afd, F_SETFL, flags | O_NONBLOCK);

    std::string block(4096, 'B');
    while (true) {
        const ssize_t n = ::write(cfd, block.data(), block.size());
        if (n > 0)
            continue;
        break;
    }

    EventLoop loop;
    auto conn = std::make_shared<TcpConnection>(&loop, cfd, 11);
    conn->set_close_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->set_message_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->ConnectionEstablished();
    Expect(conn->unsent_bytes() > 8 * 1024, "kernel unsent above move budget");

    const std::string frame(128, 'M');
    Expect(conn->TrySendLatestMove(frame), "latest move parked while kernel busy");
    Expect(conn->send_buf()->readablebytes() == static_cast<int>(frame.size()),
           "one latest frame in app buffer");
    Expect(!conn->IsWriting(), "held move does not arm EPOLLOUT");
    const int unsent_before = conn->unsent_bytes();
    conn->Write();
    Expect(conn->send_buf()->readablebytes() == static_cast<int>(frame.size()),
           "write leaves held move in app buffer");
    Expect(conn->unsent_bytes() >= unsent_before, "held move not pushed into kernel");

    const std::string ack(16, 'A');
    const auto ack_rc = conn->TrySendControl(ack);
    Expect(ack_rc == TcpConnection::WrittenDirect || ack_rc == TcpConnection::Buffered,
           "ack prepended ahead of held move");
    const std::string left = conn->CopySendBuf();
    Expect(left.size() >= frame.size() &&
               left.compare(left.size() - frame.size(), frame.size(), frame) == 0,
           "move frame stays at the tail");

    conn->HandleClose();
    conn->ConnectionDestructor();
    ::close(afd);
    ::close(lfd);
}

void TestParkedMoveRetriesAfterKernelDrains(bool early = false) {
    int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    Expect(lfd >= 0, "tcp listen retry");
    int yes = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    Expect(::bind(lfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0, "bind retry");
    Expect(::listen(lfd, 1) == 0, "listen retry");
    socklen_t alen = sizeof(addr);
    Expect(::getsockname(lfd, reinterpret_cast<sockaddr *>(&addr), &alen) == 0, "getsockname retry");

    int cfd = ::socket(AF_INET, SOCK_STREAM, 0);
    Expect(cfd >= 0, "tcp client retry");
    Expect(::connect(cfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0, "connect retry");
    int afd = ::accept(lfd, nullptr, nullptr);
    Expect(afd >= 0, "accept retry");
    int flags = ::fcntl(cfd, F_GETFL, 0);
    ::fcntl(cfd, F_SETFL, flags | O_NONBLOCK);
    flags = ::fcntl(afd, F_GETFL, 0);
    ::fcntl(afd, F_SETFL, flags | O_NONBLOCK);

    std::string block(4096, 'B');
    while (true) {
        const ssize_t n = ::write(cfd, block.data(), block.size());
        if (n > 0)
            continue;
        break;
    }

    EventLoop loop;
    auto conn = std::make_shared<TcpConnection>(&loop, cfd, 12);
    conn->set_close_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->set_message_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->ConnectionEstablished();
    const std::string frame(64, 'M');
    int committed = 0;
    conn->set_latest_move_commit_callback(
        [&](std::vector<TcpConnection::LatestMoveAck>, bool ok, int) {
            if (ok) ++committed;
        });
    std::vector<TcpConnection::LatestMoveAck> stamps(1);
    stamps.front().entity_id = 7;
    stamps.front().state_seq = 15;
    Expect(conn->TrySendLatestMove(frame, stamps), "parked move accepted");
    if (early) {
        conn->ResumeParkedMove();
        Expect(conn->holding_latest_move() && !committed, "busy socket still defers MOVE");
    }
    Expect(conn->holding_latest_move(), "move is held");

    std::thread drain([&]() {
        char buf[4096];
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (std::chrono::steady_clock::now() < deadline) {
            const ssize_t n = ::read(afd, buf, sizeof(buf));
            if (n > 0)
                continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            break;
        }
    });
    if (early) {
        // 暂不启动 EventLoop，证明可写恢复无需等已挂定时器到期。
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(900);
        while (conn->holding_latest_move() && std::chrono::steady_clock::now() < until) {
            if (!conn->move_parked_on_kernel_queue())
                conn->ResumeParkedMove();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        Expect(committed == 1, "recovery before timer commits once");
    }
    loop.RunAfter(0.45, [&loop]() { loop.Quit(); });
    loop.Loop();
    drain.join();
    Expect(committed == 1, "timer never commits a recovered frame twice");
    Expect(!conn->holding_latest_move(), "timer released the parked move");
    Expect(conn->send_buf()->readablebytes() == 0, "parked move left the app buffer");

    conn->HandleClose();
    conn->ConnectionDestructor();
    ::close(afd);
    ::close(lfd);
}

std::string LengthFrame(char mark, size_t payload) {
    std::string body(payload, mark);
    const uint32_t be = htonl(static_cast<uint32_t>(body.size()));
    std::string out(sizeof(be), '\0');
    std::memcpy(&out[0], &be, sizeof(be));
    out.append(body);
    return out;
}

void TestPartialControlDoesNotBlockLaterReplies() {
    int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    Expect(lfd >= 0, "tcp listen partial");
    int yes = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    Expect(::bind(lfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0, "bind partial");
    Expect(::listen(lfd, 1) == 0, "listen partial");
    socklen_t alen = sizeof(addr);
    Expect(::getsockname(lfd, reinterpret_cast<sockaddr *>(&addr), &alen) == 0, "getsockname partial");

    int cfd = ::socket(AF_INET, SOCK_STREAM, 0);
    Expect(cfd >= 0, "tcp client partial");
    int bufsz = 4096;
    ::setsockopt(lfd, SOL_SOCKET, SO_RCVBUF, &bufsz, sizeof(bufsz));
    ::setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &bufsz, sizeof(bufsz));
    Expect(::connect(cfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0, "connect partial");
    int afd = ::accept(lfd, nullptr, nullptr);
    Expect(afd >= 0, "accept partial");
    int flags = ::fcntl(cfd, F_GETFL, 0);
    ::fcntl(cfd, F_SETFL, flags | O_NONBLOCK);
    flags = ::fcntl(afd, F_GETFL, 0);
    ::fcntl(afd, F_SETFL, flags | O_NONBLOCK);

    std::string block(4096, 'B');
    while (true) {
        const ssize_t n = ::write(cfd, block.data(), block.size());
        if (n > 0)
            continue;
        break;
    }

    EventLoop loop;
    auto conn = std::make_shared<TcpConnection>(&loop, cfd, 21);
    conn->set_close_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->set_message_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->ConnectionEstablished();
    Expect(conn->unsent_bytes() > 1024, "kernel unsent stays above 1KB");

    const std::string move(64, 'M');
    Expect(conn->TrySendLatestMove(move), "move parked behind a full kernel queue");
    Expect(conn->holding_latest_move(), "move stays parked");

    const std::string first = LengthFrame('C', 8 * 1024);
    const auto first_rc = conn->TrySendControl(first);
    Expect(first_rc == TcpConnection::Buffered, "first control frame stays in the app buffer");

    bool split = false;
    if (conn->unsent_bytes() > 2048) {
        char tmp[2048];
        const ssize_t n = ::read(afd, tmp, sizeof(tmp));
        if (n > 0) {
            conn->Write();
            split = conn->send_partial_prefix() > 0 &&
                    conn->send_buf()->readablebytes() > static_cast<int>(move.size());
        }
    }
    Expect(split, "current control frame is only partly written");
    const size_t prefix = conn->send_partial_prefix();
    const size_t run = conn->control_run();
    const size_t hold = conn->control_hold_end();
    const size_t queued = static_cast<size_t>(conn->send_buf()->readablebytes());
    Expect(prefix + run == hold, "control_hold_end does not count the partial frame twice");
    Expect(prefix + run <= queued, "partial prefix and control_run do not overlap");
    Expect(conn->unsent_bytes() > 1024, "kernel queue still above 1KB");

    const std::string left_before = conn->CopySendBuf();
    Expect(left_before.size() >= move.size() &&
               left_before.compare(left_before.size() - move.size(), move.size(), move) == 0,
           "parked move remains at the tail after the partial write");

    const std::string heartbeat = LengthFrame('H', 24);
    const std::string second = LengthFrame('Z', 24);
    const auto hb_rc = conn->TrySendControl(heartbeat, true);
    const auto second_rc = conn->TrySendControl(second, true);
    Expect(hb_rc == TcpConnection::WrittenDirect || hb_rc == TcpConnection::Buffered,
           "heartbeat enters while the kernel queue is above 1KB");
    Expect(second_rc == TcpConnection::WrittenDirect || second_rc == TcpConnection::Buffered,
           "second move response enters while the kernel queue is above 1KB");
    const std::string left = conn->CopySendBuf();
    const auto move_at = left.rfind(move);
    const auto hb_at = left.find(heartbeat);
    const auto second_at = left.find(second);
    Expect(move_at != std::string::npos && hb_at != std::string::npos && second_at != std::string::npos,
           "later control frames are in the app buffer");
    Expect(hb_at < second_at && second_at < move_at,
           "heartbeat and the second move stay ahead of the parked move");
    const auto tail_of_first = left.rfind('C');
    Expect(tail_of_first != std::string::npos && hb_at != std::string::npos && tail_of_first < hb_at,
           "partial first move response stays ahead of the heartbeat");

    conn->HandleClose();
    conn->ConnectionDestructor();
    ::close(afd);
    ::close(lfd);
}

void TestParkedMoveStaysUntilWritable() {
    int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    Expect(lfd >= 0, "tcp listen sticky");
    int yes = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    Expect(::bind(lfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0, "bind sticky");
    Expect(::listen(lfd, 1) == 0, "listen sticky");
    socklen_t alen = sizeof(addr);
    Expect(::getsockname(lfd, reinterpret_cast<sockaddr *>(&addr), &alen) == 0, "getsockname sticky");

    int cfd = ::socket(AF_INET, SOCK_STREAM, 0);
    Expect(cfd >= 0, "tcp client sticky");
    Expect(::connect(cfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0, "connect sticky");
    int afd = ::accept(lfd, nullptr, nullptr);
    Expect(afd >= 0, "accept sticky");
    int flags = ::fcntl(cfd, F_GETFL, 0);
    ::fcntl(cfd, F_SETFL, flags | O_NONBLOCK);
    flags = ::fcntl(afd, F_GETFL, 0);
    ::fcntl(afd, F_SETFL, flags | O_NONBLOCK);

    std::string block(4096, 'B');
    while (true) {
        const ssize_t n = ::write(cfd, block.data(), block.size());
        if (n > 0)
            continue;
        break;
    }

    EventLoop loop;
    auto conn = std::make_shared<TcpConnection>(&loop, cfd, 31);
    conn->set_close_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->set_message_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->ConnectionEstablished();
    const std::string frame(64, 'M');
    Expect(conn->TrySendLatestMove(frame), "sticky move parked");
    Expect(conn->holding_latest_move(), "sticky move starts held");
    loop.RunAfter(0.3, [&loop]() { loop.Quit(); });
    loop.Loop();
    Expect(conn->holding_latest_move(), "full kernel keeps the move parked");
    Expect(!conn->latest_move_awaiting_write(), "full kernel does not push the move into the write path");
    Expect(conn->send_buf()->readablebytes() == static_cast<int>(frame.size()),
           "parked frame stays in the app buffer");

    conn->HandleClose();
    conn->ConnectionDestructor();
    ::close(afd);
    ::close(lfd);
}

void TestFullKernelDoesNotStickTheSameMove() {
    int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    Expect(lfd >= 0, "tcp listen rotate");
    int yes = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    Expect(::bind(lfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0, "bind rotate");
    Expect(::listen(lfd, 1) == 0, "listen rotate");
    socklen_t alen = sizeof(addr);
    Expect(::getsockname(lfd, reinterpret_cast<sockaddr *>(&addr), &alen) == 0, "getsockname rotate");

    int cfd = ::socket(AF_INET, SOCK_STREAM, 0);
    Expect(cfd >= 0, "tcp client rotate");
    Expect(::connect(cfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0, "connect rotate");
    int afd = ::accept(lfd, nullptr, nullptr);
    Expect(afd >= 0, "accept rotate");
    int flags = ::fcntl(cfd, F_GETFL, 0);
    ::fcntl(cfd, F_SETFL, flags | O_NONBLOCK);
    flags = ::fcntl(afd, F_GETFL, 0);
    ::fcntl(afd, F_SETFL, flags | O_NONBLOCK);

    std::string block(4096, 'B');
    while (true) {
        const ssize_t n = ::write(cfd, block.data(), block.size());
        if (n > 0)
            continue;
        break;
    }

    EventLoop loop;
    auto conn = std::make_shared<TcpConnection>(&loop, cfd, 41);
    conn->set_close_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->set_message_callback([](const std::shared_ptr<TcpConnection> &) {});
    int callbacks = 0;
    int committed = 0;
    conn->set_latest_move_commit_callback(
        [&](std::vector<TcpConnection::LatestMoveAck>, bool ok, int) {
            ++callbacks;
            if (ok)
                ++committed;
        });
    conn->ConnectionEstablished();
    const std::string frame(64, 'M');
    std::vector<TcpConnection::LatestMoveAck> acks(1);
    acks[0].entity_id = 7;
    acks[0].state_seq = 1;
    Expect(conn->TrySendLatestMove(frame, acks), "acked move parked on a full kernel");
    Expect(conn->holding_latest_move(), "acked move starts held");
    loop.RunAfter(1.3, [&loop]() { loop.Quit(); });
    loop.Loop();
    Expect(conn->holding_latest_move(), "full kernel keeps the latest move parked");
    Expect(!conn->latest_move_awaiting_write(), "EAGAIN does not mark the move as already handed to the kernel");
    Expect(conn->send_buf()->readablebytes() == static_cast<int>(frame.size()),
           "unwritten move stays intact in the app buffer");
    Expect(callbacks == 0, "a frame the kernel refused is not reported as finished");
    (void)committed;

    conn->HandleClose();
    conn->ConnectionDestructor();
    ::close(afd);
    ::close(lfd);
}

void TestReadBurstSyscallCount() {
    int fds[2];
    Expect(MakeNonBlockingPair(fds), "socketpair read burst");
    EventLoop loop;
    auto conn = std::make_shared<TcpConnection>(&loop, fds[0], 77);
    conn->set_close_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->set_message_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->ConnectionEstablished();
    const uint64_t calls_before = ServerStats::tcp_read_syscalls.load();
    const uint64_t wakes_before = ServerStats::tcp_read_wakeups.load();
    const std::string chunk(64 * 1024, 'r');
    size_t written = 0;
    const size_t total = 1024 * 1024;
    int guard = 0;
    while (written < total && guard < 64 && conn->state() == TcpConnection::Connected) {
        while (written < total) {
            const size_t n = std::min(chunk.size(), total - written);
            const ssize_t w = ::write(fds[1], chunk.data(), n);
            if (w > 0) {
                written += static_cast<size_t>(w);
                continue;
            }
            break;
        }
        conn->HandleMessage();
        ++guard;
    }
    const uint64_t calls = ServerStats::tcp_read_syscalls.load() - calls_before;
    const uint64_t wakes = ServerStats::tcp_read_wakeups.load() - wakes_before;
    std::cout << "read burst bytes=" << written
              << " app=" << (conn->read_buf() ? conn->read_buf()->readablebytes() : -1)
              << " syscalls=" << calls << " wakeups=" << wakes
              << " (1KB reads would be 1024)\n";
    Expect(written == total, "1MB accepted by the peer socket");
    Expect(conn->read_buf() && static_cast<size_t>(conn->read_buf()->readablebytes()) == total,
           "1MB landed in the read buffer");
    Expect(calls > 0 && calls <= 64, "1MB uses far fewer than 1024 one-kilobyte reads");
    Expect(wakes > 0 && wakes <= 32, "wake cap keeps the burst to a handful of wakeups");
    conn->HandleClose();
    conn->ConnectionDestructor();
    ::close(fds[1]);
}

std::string ReadAvailable(int fd) {
    std::string out;
    char buf[1024];
    while (true) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) {
            out.append(buf, static_cast<size_t>(n));
            continue;
        }
        break;
    }
    return out;
}

std::string CaptureIdleSendOrder(bool v2) {
    if (v2)
        ::setenv("LUNASERVER_SENDBUF_V2", "1", 1);
    else
        ::unsetenv("LUNASERVER_SENDBUF_V2");
    int fds[2];
    if (!MakeNonBlockingPair(fds))
        return {};
    EventLoop loop;
    auto conn = std::make_shared<TcpConnection>(&loop, fds[0], v2 ? 81 : 82);
    conn->set_close_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->set_message_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->ConnectionEstablished();
    conn->TrySendControl("CCCC");
    conn->TrySendLatestMove(std::string(8, 'M'));
    const std::string got = ReadAvailable(fds[1]);
    conn->HandleClose();
    conn->ConnectionDestructor();
    ::close(fds[1]);
    return got;
}

void TestSendBufV2MatchesIdleOrder() {
    const std::string old_bytes = CaptureIdleSendOrder(false);
    const std::string new_bytes = CaptureIdleSendOrder(true);
    ::unsetenv("LUNASERVER_SENDBUF_V2");
    std::cout << "idle send bytes old=" << old_bytes.size() << " v2=" << new_bytes.size() << "\n";
    Expect(old_bytes == "CCCCMMMMMMMM", "old path writes control then the move");
    Expect(new_bytes == old_bytes, "v2 idle byte stream matches the old path");
}

void TestSendBufV2LeaveDropsUnwrittenMove() {
    ::setenv("LUNASERVER_SENDBUF_V2", "1", 1);
    int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    Expect(lfd >= 0, "tcp listen v2");
    int yes = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    Expect(::bind(lfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0, "bind v2");
    Expect(::listen(lfd, 1) == 0, "listen v2");
    socklen_t alen = sizeof(addr);
    Expect(::getsockname(lfd, reinterpret_cast<sockaddr *>(&addr), &alen) == 0, "getsockname v2");
    int cfd = ::socket(AF_INET, SOCK_STREAM, 0);
    Expect(cfd >= 0, "tcp client v2");
    Expect(::connect(cfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0, "connect v2");
    int afd = ::accept(lfd, nullptr, nullptr);
    Expect(afd >= 0, "accept v2");
    int flags = ::fcntl(cfd, F_GETFL, 0);
    ::fcntl(cfd, F_SETFL, flags | O_NONBLOCK);
    flags = ::fcntl(afd, F_GETFL, 0);
    ::fcntl(afd, F_SETFL, flags | O_NONBLOCK);
    const std::string block(4096, 'B');
    while (::write(cfd, block.data(), block.size()) > 0) {
    }

    EventLoop loop;
    auto conn = std::make_shared<TcpConnection>(&loop, cfd, 83);
    int replaced = 0;
    int committed = 0;
    conn->set_close_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->set_message_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->set_latest_move_commit_callback(
        [&](std::vector<TcpConnection::LatestMoveAck>, bool ok, int) {
            if (ok)
                ++committed;
            else
                ++replaced;
        });
    conn->ConnectionEstablished();
    const std::string frame(64, 'M');
    std::vector<TcpConnection::LatestMoveAck> acks(1);
    acks[0].entity_id = 7;
    acks[0].state_seq = 3;
    Expect(conn->TrySendLatestMove(frame, acks), "v2 move accepted while the kernel queue is full");
    Expect(conn->holding_latest_move(), "v2 move stays parked");
    Expect(committed == 0, "parked v2 move is not committed");
    const auto rc = conn->TrySendControl("LEAVE", true, std::vector<uint64_t>{7});
    Expect(rc == TcpConnection::WrittenDirect || rc == TcpConnection::Buffered, "leave entered the v2 buffer");
    Expect(replaced == 1, "leave drops the parked entity");
    Expect(committed == 0, "dropped move was not committed");
    const std::string queued = conn->CopySendBuf();
    Expect(queued.find(frame) == std::string::npos, "dropped move is not in the app buffer");
    ::unsetenv("LUNASERVER_SENDBUF_V2");
    conn->HandleClose();
    conn->ConnectionDestructor();
    ::close(afd);
    ::close(lfd);
}

void TestFiftyIdleReadsAfterBurst() {
    EventLoop loop;
    struct Idle {
        int peer = -1;
        std::shared_ptr<TcpConnection> conn;
    };
    std::vector<Idle> idles;
    idles.reserve(50);
    for (int i = 0; i < 50; ++i) {
        int fds[2];
        Expect(MakeNonBlockingPair(fds), "socketpair idle");
        Idle item;
        item.peer = fds[1];
        item.conn = std::make_shared<TcpConnection>(&loop, fds[0], static_cast<uint64_t>(200 + i));
        item.conn->set_close_callback([](const std::shared_ptr<TcpConnection> &) {});
        item.conn->set_message_callback([](const std::shared_ptr<TcpConnection> &) {});
        item.conn->ConnectionEstablished();
        idles.push_back(std::move(item));
    }
    int burst_fds[2];
    Expect(MakeNonBlockingPair(burst_fds), "socketpair burst beside idle");
    auto burst = std::make_shared<TcpConnection>(&loop, burst_fds[0], 199);
    burst->set_close_callback([](const std::shared_ptr<TcpConnection> &) {});
    burst->set_message_callback([](const std::shared_ptr<TcpConnection> &) {});
    burst->ConnectionEstablished();
    const std::string chunk(64 * 1024, 'b');
    size_t stuffed = 0;
    while (stuffed < 256 * 1024) {
        const ssize_t n = ::write(burst_fds[1], chunk.data(), chunk.size());
        if (n > 0) {
            stuffed += static_cast<size_t>(n);
            continue;
        }
        break;
    }
    burst->HandleMessage();
    int seen = 0;
    int64_t worst_us = 0;
    const char beat = 'h';
    for (auto &item : idles) {
        Expect(::write(item.peer, &beat, 1) == 1, "idle byte queued");
        const auto t0 = std::chrono::steady_clock::now();
        item.conn->HandleMessage();
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        if (us > worst_us)
            worst_us = us;
        if (item.conn->read_buf() && item.conn->read_buf()->readablebytes() == 1)
            ++seen;
    }
    std::cout << "idle reads after burst n=" << seen << " worst_us=" << worst_us << "\n";
    Expect(seen == 50, "fifty idle connections were read");
    Expect(worst_us < 20000, "an idle read stays under 20ms after a capped burst");
    burst->HandleClose();
    burst->ConnectionDestructor();
    ::close(burst_fds[1]);
    for (auto &item : idles) {
        item.conn->HandleClose();
        item.conn->ConnectionDestructor();
        ::close(item.peer);
    }
}

void TestParkedMoveDecisionReleasesDuringRetransmit() {
    Expect(DecideParkedMove(true, 0, 0) == ParkedMoveDecision::WriteRoom,
           "retransmit flag alone does not hold the move");
    Expect(DecideParkedMove(true, 64 * 1024, 0) == ParkedMoveDecision::SkipUnsent,
           "retransmit with a full notsent queue still waits");
    Expect(DecideParkedMove(true, 64 * 1024, 265000) == ParkedMoveDecision::SkipUnsent,
           "age does not force a write into a full notsent queue");
    Expect(DecideParkedMove(false, 20 * 1024, 0) == ParkedMoveDecision::SkipUnsent,
           "unsent above 16KB waits");
    Expect(DecideParkedMove(false, 16 * 1024, 0) == ParkedMoveDecision::WriteRoom,
           "unsent at 16KB can be written");
    Expect(DecideParkedMove(false, 1024, 0) == ParkedMoveDecision::WriteRoom,
           "small unsent writes immediately");
}

}  // namespace

void TestSendFileWaitsInsteadOfSpinning() {
    int fds[2];
    Expect(MakeNonBlockingPair(fds), "socketpair sendfile");
    EventLoop loop;
    auto conn = std::make_shared<TcpConnection>(&loop, fds[0], 41);
    conn->set_close_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->set_message_callback([](const std::shared_ptr<TcpConnection> &) {});
    conn->ConnectionEstablished();
    conn->set_max_send_buf_bytes(1024 * 1024);
    int snd = 4 * 1024;
    setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &snd, sizeof(snd));

    std::string payload(256 * 1024, '\0');
    for (size_t i = 0; i < payload.size(); ++i)
        payload[i] = static_cast<char>(i & 0xff);
    const char *path = "/tmp/lunaserver_sendfile_resume.bin";
    const int filefd = ::open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
    Expect(filefd >= 0, "sendfile temp open");
    if (filefd >= 0) {
        Expect(::write(filefd, payload.data(), payload.size()) ==
                   static_cast<ssize_t>(payload.size()),
               "sendfile temp write");
        Expect(::lseek(filefd, 0, SEEK_SET) == 0, "sendfile rewind");
        const auto t0 = std::chrono::steady_clock::now();
        conn->SendFile(filefd, static_cast<int>(payload.size()));
        ::close(filefd);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        Expect(ms < 500, "SendFile returned while socket was not writable");

        std::string got;
        got.reserve(payload.size());
        char buf[8192];
        for (int spin = 0; spin < 10000 && got.size() < payload.size(); ++spin) {
            while (true) {
                const ssize_t n = ::read(fds[1], buf, sizeof(buf));
                if (n > 0) {
                    got.append(buf, static_cast<size_t>(n));
                    continue;
                }
                break;
            }
            if (got.size() >= payload.size())
                break;
            if (conn->state() == TcpConnection::Connected)
                conn->HandleWrite();
        }
        Expect(got.size() == payload.size(), "sendfile delivered full file");
        Expect(got == payload, "sendfile bytes match without skip or repeat");
        conn->HandleClose();
        conn->ConnectionDestructor();
    }
    ::close(fds[1]);
    ::unlink(path);
}

int main(int argc, char **argv) {
    TestSmallPushWindow();
    if (argc == 2 && std::strcmp(argv[1], "--small-push") == 0)
        return g_fail ? 1 : 0;
    TestConnIdWidth();
    TestCleanupOnClose();
    TestSendQueueLimitCloses();
    TestDisableWriteAfterDrain();
    TestLatestMoveSendsWhenIdle();
    TestLatestMoveHeldWhileKernelBusy();
    TestParkedMoveRetriesAfterKernelDrains();
    TestParkedMoveRetriesAfterKernelDrains(true);
    TestParkedMoveStaysUntilWritable();
    TestFullKernelDoesNotStickTheSameMove();
    TestReadBurstSyscallCount();
    TestFiftyIdleReadsAfterBurst();
    TestSendBufV2MatchesIdleOrder();
    TestSendBufV2LeaveDropsUnwrittenMove();
    TestParkedMoveDecisionReleasesDuringRetransmit();
    TestPartialControlDoesNotBlockLaterReplies();
    TestSendFileWaitsInsteadOfSpinning();
    {
        // P0-04: 验证发包水位单调递增（MOVE 16KB < 普通战斗推送 24KB < 紧急推送 32KB），
        // 消除 MOVE 填到 16KB 导致普通战斗推送被 8KB NormalCap 拒发的水位倒挂。
        const int move_cap = LatestMoveKernelBudgetBytes();
        const int normal_cap = NormalPushWatermarkBytes();
        const int urgent_cap = UrgentPushWatermarkBytes();
        Expect(move_cap == 16 * 1024 && normal_cap == 24 * 1024 && urgent_cap == 32 * 1024,
               "monotonic send watermarks: move(16KB) < normal(24KB) < urgent(32KB)");
        Expect(ShouldAcceptSoftPush(move_cap, 128, false),
               "combat push accepted when kernel is at 16KB MOVE park budget");
        Expect(ShouldAcceptSoftPush(normal_cap - 128, 128, false),
               "combat push accepted at exact 24KB boundary");
        Expect(!ShouldAcceptSoftPush(normal_cap, 128, false),
               "combat push rejected above 24KB bounded cap");
        Expect(ShouldAcceptSoftPush(normal_cap, 128, true),
               "urgent push still accepted between 24KB and 32KB");
        Expect(!ShouldAcceptSoftPush(urgent_cap, 128, true),
               "urgent push rejected above 32KB bounded cap");
        Expect(ShouldAcceptSoftPush(0, 65536, false),
               "empty queue always accepts first frame");
    }
    if (g_fail) {
        std::cerr << "reactor_integration_test failures=" << g_fail << "\n";
        return 1;
    }
    std::cout << "reactor_integration_test PASS\n";
    return 0;
}
