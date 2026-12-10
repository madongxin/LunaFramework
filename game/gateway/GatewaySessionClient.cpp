/**
 * @file GatewaySessionClient.cpp
 * @brief GatewaySessionClient 实现：SessionService 会话生命周期与幂等重试封装。
 */
#include "GatewaySessionClient.h"

#include "GatewayAuthClients.h"
#include "Logging.h"

#include <brpc/channel.h>

#include <algorithm>

GatewaySessionClient &GatewaySessionClient::Instance() {
    static GatewaySessionClient g;
    return g;
}

bool GatewaySessionClient::ready() const { return GatewayAuthClients::Instance().ready(); }

/** 调用 SessionService.AcquireSession；依赖请求内 `operation_id` 实现多 peer 安全重试。 */
bool GatewaySessionClient::AcquireSession(const sess::AcquireSessionRequest &req,
                                          sess::AcquireSessionResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    const int timeout_ms = GatewayAuthClients::Instance().timeout_ms();
    // 变更类：框架 max_retry=0；多 peer 时应用层按 peer 数重试（依赖 operation_id 幂等）
    const size_t tries = std::max<size_t>(1, s->session_peer_count);
    for (size_t i = 0; i < tries; ++i) {
        sess::SessionService_Stub stub(s->session.get());
        brpc::Controller cntl;
        cntl.set_timeout_ms(timeout_ms);
        stub.AcquireSession(&cntl, &req, rsp, nullptr);
        if (!cntl.Failed())
            return true;
        if (i + 1 < tries)
            LOG_WARN << "GatewaySessionClient AcquireSession retry peer_fail=" << cntl.ErrorText();
    }
    return false;
}

/** 调用 SessionService.ReconnectV2（支持多 peer 幂等重试）。 */
bool GatewaySessionClient::ReconnectV2(const sess::ReconnectRequest &req,
                                       sess::ReconnectResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    const int timeout_ms = GatewayAuthClients::Instance().timeout_ms();
    const size_t tries = std::max<size_t>(1, s->session_peer_count);
    for (size_t i = 0; i < tries; ++i) {
        sess::SessionService_Stub stub(s->session.get());
        brpc::Controller cntl;
        cntl.set_timeout_ms(timeout_ms);
        stub.ReconnectV2(&cntl, &req, rsp, nullptr);
        if (!cntl.Failed())
            return true;
        if (i + 1 < tries)
            LOG_WARN << "GatewaySessionClient ReconnectV2 retry peer_fail=" << cntl.ErrorText();
    }
    return false;
}

/** 调用 SessionService.PrepareReconnect（两阶段重连预占，支持多 peer 重试）。 */
bool GatewaySessionClient::PrepareReconnect(const sess::PrepareReconnectRequest &req,
                                            sess::PrepareReconnectResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    const int timeout_ms = GatewayAuthClients::Instance().timeout_ms();
    const size_t tries = std::max<size_t>(1, s->session_peer_count);
    for (size_t i = 0; i < tries; ++i) {
        sess::SessionService_Stub stub(s->session.get());
        brpc::Controller cntl;
        cntl.set_timeout_ms(timeout_ms);
        stub.PrepareReconnect(&cntl, &req, rsp, nullptr);
        if (!cntl.Failed())
            return true;
        if (i + 1 < tries) {
            LOG_WARN << "GatewaySessionClient PrepareReconnect retry peer_fail="
                     << cntl.ErrorText();
        }
    }
    return false;
}

/** 调用 SessionService.CommitReconnect（两阶段重连提交，支持多 peer 重试）。 */
bool GatewaySessionClient::CommitReconnect(const sess::CommitReconnectRequest &req,
                                           sess::CommitReconnectResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    const int timeout_ms = GatewayAuthClients::Instance().timeout_ms();
    const size_t tries = std::max<size_t>(1, s->session_peer_count);
    for (size_t i = 0; i < tries; ++i) {
        sess::SessionService_Stub stub(s->session.get());
        brpc::Controller cntl;
        cntl.set_timeout_ms(timeout_ms);
        stub.CommitReconnect(&cntl, &req, rsp, nullptr);
        if (!cntl.Failed())
            return true;
        if (i + 1 < tries) {
            LOG_WARN << "GatewaySessionClient CommitReconnect retry peer_fail="
                     << cntl.ErrorText();
        }
    }
    return false;
}

/** 回滚未提交的两阶段重连。 */
bool GatewaySessionClient::AbortReconnect(const sess::AbortReconnectRequest &req,
                                          sess::AbortReconnectResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.AbortReconnect(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 标记会话断线进入宽限期（不等于登出）。 */
bool GatewaySessionClient::MarkDisconnectedV2(const sess::MarkDisconnectedRequest &req,
                                              sess::MarkDisconnectedResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.MarkDisconnectedV2(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 查询幂等操作记录（常用于 AcquireSession/Reconnect 超时后的结果确认）。 */
bool GatewaySessionClient::GetSessionOperation(const sess::GetSessionOperationRequest &req,
                                               sess::GetSessionOperationResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.GetSessionOperation(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 执行权威登出。 */
bool GatewaySessionClient::LogoutV2(const sess::LogoutRequest &req, sess::LogoutResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.LogoutV2(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 顶号场景下 BindPlayer 失败后的补偿：恢复被替换的前序会话。 */
bool GatewaySessionClient::RestorePreviousSession(const sess::RestorePreviousSessionRequest &req,
                                                  sess::RestorePreviousSessionResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.RestorePreviousSession(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 通知 Session 服务旧会话已被新连接顶替。 */
bool GatewaySessionClient::NotifySessionReplaced(const sess::NotifySessionReplacedRequest &req,
                                                 sess::NotifySessionReplacedResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    sess::SessionService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.NotifySessionReplaced(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}
