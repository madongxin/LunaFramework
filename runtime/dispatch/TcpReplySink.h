#pragma once

/**
 * @file TcpReplySink.h
 * @brief ReplySink 的 TCP 实现：经 TcpConnection 回写已成帧响应
 *
 * CloseConnection 投递到连接所属 EventLoop；Push 应用 tcp_connection() 弱引用。
 */

#include "AoiViewerPose.h"
#include "ReplySink.h"

#include <memory>
#include <string>
#include <vector>

class EventLoop;
class TcpConnection;

/**
 * 从发送缓冲里丢掉只含移动的 AOI 帧，给全量快照和 ENTER/LEAVE 腾位置。
 * keep_newest 为真时留下最后一帧移动，避免观察者停在进图那一帧。
 */
size_t DropQueuedAoiMoveFrames(TcpConnection *conn, bool keep_newest = false);
/**
 * 还没写出第一个字节的 AOI 帧里，去掉这些实体的事件并重编码。
 * 其它实体留下。半帧前缀和已经进内核的字节不动。
 * 返回删掉的事件数。必须在连接自己的 EventLoop 上调用。
 */
size_t FilterQueuedAoiEntities(TcpConnection *conn, const std::vector<uint64_t> &drop_ids);
/**
 * 心跳和 RPC 回包写出前调用。应答插到队首；多出来的旧移动帧丢掉，
 * 但至少留一帧最新位置。不因为发送缓冲积压关连接。
 */
void MakeRoomForControl(TcpConnection *conn);

/**
 * 只在连接自己的 EventLoop 上调用。
 * 1 = 整帧已经离开应用缓冲。2 = 还在应用缓冲里，下一条要等它离开。
 * 0 = 还连着，回包在有序队列里等补发。小于 0 = 连接已关。
 * kind 必须是字符串字面量。
 */
int SubmitControlOnLoop(const std::shared_ptr<TcpConnection> &conn, uint64_t seq, const char *kind,
                        const std::string &frame);

/** Gateway 注册的权威坐标观察回调（在连接所属 EventLoop 线程触发，避免反向依赖 gateway）。 */
using AuthorityPoseObserverFn = void (*)(uint64_t conn_id, const AoiViewerPoseUpdate &update);
void SetAuthorityPoseObserver(AuthorityPoseObserverFn fn);

/** 将 Send 回投到连接所属 EventLoop，保证只在 IO 线程改 TcpConnection */
class TcpReplySink : public ReplySink {
public:
    explicit TcpReplySink(const std::shared_ptr<TcpConnection> &conn);

    void SendFrame(const std::string &response_frame) override;
    void CloseConnection() override;
    std::shared_ptr<TcpConnection> tcp_connection() const override;

private:
    std::weak_ptr<TcpConnection> conn_;
    EventLoop *loop_ = nullptr;
};
