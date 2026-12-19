/**
 * @file GatewayAuthClient.cpp
 * @brief GatewayAuthClient 实现：AuthService.Login / AuthService.Register。
 */
#include "GatewayAuthClient.h"

#include "GatewayRpcChannels.h"
#include "Logging.h"

#include <brpc/channel.h>

#include <algorithm>

GatewayAuthClient &GatewayAuthClient::Instance() {
    static GatewayAuthClient g;
    return g;
}

bool GatewayAuthClient::ready() const { return GatewayRpcChannels::Instance().ready(); }

/** 调用 AuthService.Login；多节点时在传输失败后按 peer 数量切节点重试。 */
bool GatewayAuthClient::Login(const auth::LoginRequest &req, auth::LoginResponse *rsp) {
    auto s = GatewayRpcChannels::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    const int timeout_ms = GatewayRpcChannels::Instance().timeout_ms();
    const size_t tries = req.account_ticket().empty() ? std::max<size_t>(1, s->session_peer_count) : 1;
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
    auto s = GatewayRpcChannels::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    const int timeout_ms = GatewayRpcChannels::Instance().timeout_ms();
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

// 与注册共用接入队列；账号操作只发一次，不重放单次票据。
bool GatewayAuthClient::Characters(const game::GameRequest &req, game::GameResponse *rsp) {
    auto s = GatewayRpcChannels::Instance().CurrentSnapshot();
    if (!s || !s->session || !rsp)
        return false;
    auth::AuthService_Stub stub(s->session.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayRpcChannels::Instance().timeout_ms());
    game::CharacterRoster *body = nullptr;
    switch (req.body_case()) {
    case game::GameRequest::kAccountLogin:
        body = rsp->mutable_account_login();
        stub.AccountLogin(&cntl, &req.account_login(), body, nullptr);
        break;
    case game::GameRequest::kListCharacters:
        body = rsp->mutable_list_characters();
        stub.ListCharacters(&cntl, &req.list_characters(), body, nullptr);
        break;
    case game::GameRequest::kCreateCharacter:
        body = rsp->mutable_create_character();
        stub.CreateCharacter(&cntl, &req.create_character(), body, nullptr);
        break;
    case game::GameRequest::kDeleteCharacter:
        body = rsp->mutable_delete_character();
        stub.DeleteCharacter(&cntl, &req.delete_character(), body, nullptr);
        break;
    default:
        return false;
    }
    if (cntl.Failed())
        return false;
    rsp->set_ok(body->ok());
    rsp->set_error_code(body->error_code());
    rsp->set_message(body->ok() ? "ok" : body->error_code());
    return true;
}
