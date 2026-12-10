/**
 * @file GatewayAuthClient.cpp
 * @brief GatewayAuthClient 实现：AuthService.Login / AuthService.Register。
 */
#include "GatewayAuthClient.h"

#include "GatewayAuthClients.h"
#include "Logging.h"

#include <brpc/channel.h>

#include <algorithm>

GatewayAuthClient &GatewayAuthClient::Instance() {
    static GatewayAuthClient g;
    return g;
}

bool GatewayAuthClient::ready() const { return GatewayAuthClients::Instance().ready(); }

/** 调用 AuthService.Login；多节点时在传输失败后按 peer 数量切节点重试。 */
bool GatewayAuthClient::Login(const auth::LoginRequest &req, auth::LoginResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    const int timeout_ms = GatewayAuthClients::Instance().timeout_ms();
    const size_t tries = std::max<size_t>(1, s->session_peer_count);
    for (size_t i = 0; i < tries; ++i) {
        auth::AuthService_Stub stub(s->session.get());
        brpc::Controller cntl;
        cntl.set_timeout_ms(timeout_ms);
        stub.Login(&cntl, &req, rsp, nullptr);
        if (!cntl.Failed())
            return true;
        if (i + 1 < tries)
            LOG_WARN << "GatewayAuthClient Login retry peer_fail=" << cntl.ErrorText();
    }
    return false;
}

/** 调用 AuthService.Register；多节点时按 peer 数量应用层重试。 */
bool GatewayAuthClient::Register(const auth::RegisterRequest &req, auth::RegisterResponse *rsp) {
    auto s = GatewayAuthClients::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    const int timeout_ms = GatewayAuthClients::Instance().timeout_ms();
    const size_t tries = std::max<size_t>(1, s->session_peer_count);
    for (size_t i = 0; i < tries; ++i) {
        auth::AuthService_Stub stub(s->session.get());
        brpc::Controller cntl;
        cntl.set_timeout_ms(timeout_ms);
        stub.Register(&cntl, &req, rsp, nullptr);
        if (!cntl.Failed())
            return true;
        if (i + 1 < tries)
            LOG_WARN << "GatewayAuthClient Register retry peer_fail=" << cntl.ErrorText();
    }
    return false;
}
