#pragma once

/**
 * @file Buffer.h
 * @brief 应用层读写缓冲区，三段布局：
 *
 *   [0 .. read_index_)            已经读走的空档，读空后会把剩余字节搬回这里
 *   [read_index_ .. write_index_) 可读数据
 *   [write_index_ .. size)        可写尾部
 *
 * 新建时读、写指针都停在 kPrependIndex，前面留出 8 字节。当前没有往这 8 字节里写长度，
 * 它只用来在读走一部分之后把剩余数据搬回固定位置，避免每次 Append 都扩容。
 *
 * 读路径把 socket 数据 Append / HasWritten 进缓冲区，业务再 Retrieve。
 * 写路径把没写进内核的字节留在这里，EPOLLOUT 时按可读区间写走。
 */

#include <memory>
#include <vector>
#include <string>
#include <cstring>
#include "common.h"

/** 可读区的起始下标。前面的字节是搬移数据时的落点。 */
static const int kPrependIndex = 8;
/** 新建缓冲区的容量，含前面的保留区。 */
static const int kInitialSize = 1024;
/** 单连接读缓冲软上限（字节）；超过由 TcpConnection 关闭连接 */
static const int kDefaultMaxReadBufBytes = 8 * 1024 * 1024;
/** 单连接发送队列软上限（字节） */
static const int kDefaultMaxSendBufBytes = 4 * 1024 * 1024;

class Buffer {
public:
    DISALLOW_COPY_AND_MOVE(Buffer);

    Buffer();
    ~Buffer();

    char *begin();
    const char *begin() const;
    char *beginread();
    const char *beginread() const;
    char *beginwrite();
    const char *beginwrite() const;

    /** message 必须以空字符结尾。二进制内容用带长度的 Append。 */
    void Append(const char *message);
    void Append(const char *message, int len);
    void Append(const std::string &message);
    /**
     * 调用方已经把数据写进 beginwrite() 后面。把写指针前移 len。
     * len 超过可写区时只前移到缓冲区末尾，所以写之前要先 EnsureWritableBytes。
     */
    void HasWritten(int len);

    int readablebytes() const;
    int writablebytes() const;
    int prependablebytes() const;

    char *Peek();
    const char *Peek() const;
    /** len 由调用方保证不超过 readablebytes()。 */
    std::string PeekAsString(int len);
    std::string PeekAllAsString();

    void Retrieve(int len);
    std::string RetrieveAsString(int len);
    void RetrieveAll();
    std::string RetrieveAllAsString();
    void RetrieveUtil(const char *end);
    std::string RetrieveUtilAsString(const char *end);

    void EnsureWritableBytes(int len);

private:
    std::vector<char> buffer_;
    int read_index_;
    int write_index_;
};
