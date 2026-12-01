/**
 * @file Buffer.cpp
 * @brief Buffer 实现。
 */

#include "Buffer.h"
#include <string>
#include <assert.h>
#include <cstring>

Buffer::Buffer()
    : buffer_(kInitialSize)
    , read_index_(kPrependIndex)
    , write_index_(kPrependIndex) {}

Buffer::~Buffer() {}

char *Buffer::begin() { return buffer_.data(); }
const char *Buffer::begin() const { return buffer_.data(); }
char *Buffer::beginread() { return begin() + read_index_; }
const char *Buffer::beginread() const { return begin() + read_index_; }
char *Buffer::beginwrite() { return begin() + write_index_; }
const char *Buffer::beginwrite() const { return begin() + write_index_; }

void Buffer::Append(const char *message) { Append(message, static_cast<int>(strlen(message))); }

void Buffer::Append(const char *message, int len) {
    EnsureWritableBytes(len);
    std::copy(message, message + len, beginwrite());
    write_index_ += len;
}

void Buffer::Append(const std::string &message) {
    Append(message.data(), static_cast<int>(message.size()));
}

void Buffer::HasWritten(int len) {
    if (len <= 0)
        return;
    if (len > writablebytes())
        len = writablebytes();
    write_index_ += len;
}

int Buffer::readablebytes() const { return write_index_ - read_index_; }
int Buffer::writablebytes() const { return static_cast<int>(buffer_.size()) - write_index_; }
int Buffer::prependablebytes() const { return read_index_; }

char *Buffer::Peek() { return beginread(); }
const char *Buffer::Peek() const { return beginread(); }

std::string Buffer::PeekAsString(int len) { return std::string(beginread(), beginread() + len); }

std::string Buffer::PeekAllAsString() { return std::string(beginread(), beginwrite()); }

void Buffer::Retrieve(int len) {
    assert(len >= 0);
    assert(readablebytes() >= len);
    if (len < readablebytes()) {
        read_index_ += len;
        return;
    }
    // 读指针追上写指针。两个指针都回到保留区，后面的 Append 继续用这块内存。
    RetrieveAll();
}

void Buffer::RetrieveAll() {
    write_index_ = kPrependIndex;
    read_index_ = write_index_;
}

void Buffer::RetrieveUtil(const char *end) {
    assert(end >= beginread());
    assert(end <= beginwrite());
    read_index_ += static_cast<int>(end - beginread());
}

std::string Buffer::RetrieveAsString(int len) {
    assert(read_index_ + len <= write_index_);

    // Peek* 已返回临时对象，勿再 std::move（避免 pessimizing-move）
    std::string ret = PeekAsString(len);
    Retrieve(len);
    return ret;
}

std::string Buffer::RetrieveUtilAsString(const char *end) {
    assert(beginwrite() >= end);
    std::string ret = PeekAsString(static_cast<int>(end - beginread()));
    RetrieveUtil(end);
    return ret;
}

std::string Buffer::RetrieveAllAsString() {
    // 可读为空时返回空串，避免网关 putback 等路径在「整批帧已 Retrieve 完」时 assert 崩进程。
    if (readablebytes() <= 0)
        return std::string();
    std::string ret = PeekAllAsString();
    RetrieveAll();
    return ret;
}

void Buffer::EnsureWritableBytes(int len) {
    if (writablebytes() >= len)
        return;
    // 尾部不够、但「已读空档 + 尾部」够放下保留区和这次写入时，把未读字节搬回 kPrependIndex。
    // 读指针一定大于 kPrependIndex，否则尾部本身就够用，上面已经返回。搬移区间不会重叠。
    if (writablebytes() + prependablebytes() >= kPrependIndex + len) {
        const int readable = readablebytes();
        std::memmove(begin() + kPrependIndex, beginread(), static_cast<size_t>(readable));
        read_index_ = kPrependIndex;
        write_index_ = kPrependIndex + readable;
    } else {
        buffer_.resize(write_index_ + len);
    }
}
