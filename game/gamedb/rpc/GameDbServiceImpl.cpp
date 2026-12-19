/**
 * @file GameDbServiceImpl.cpp
 * @brief GameDbServiceImpl 实现
 */
#include "GameDbServiceImpl.h"

#include "AsyncMysqlGameDbRepository.h"
#include "GameService.h"
#include "IGameDbRepository.h"
#include "TraceContext.h"
#include "PlayerAccountStore.h"
#include "FriendStore.h"

#include <brpc/controller.h>

#include <utility>

void GameDbServiceImpl::ClaimMailAttachments(::google::protobuf::RpcController *controller,
                                             const ::gdb::ClaimMailReq *request,
                                             ::gdb::ClaimMailRsp *response,
                                             ::google::protobuf::Closure *done) {
    brpc::ClosureGuard done_guard(done);
    auto *cntl = static_cast<brpc::Controller *>(controller);
    const std::string incoming_trace =
        !request->trace_id().empty()
            ? request->trace_id()
            : (cntl ? luna::TraceContext::DecodeAttachment(cntl->request_attachment().to_string())
                    : std::string());
    luna::ScopedTrace tr(incoming_trace, "gdb", request->player_id());
    GameDbMailClaimRequest req;
    req.player_id = request->player_id();
    req.mail_id = request->mail_id();
    req.idempotency_key = request->idempotency_key();
    req.trace_id = tr.trace_id();
    req.inventory_soft_cap =
        request->inventory_soft_cap() > 0 ? request->inventory_soft_cap() : 999999;
    for (int i = 0; i < request->bag_snapshot_size(); ++i)
        req.bag_snapshot[request->bag_snapshot(i).item_id()] = request->bag_snapshot(i).count();

    auto result = AsyncMysqlGameDbRepository::Instance().ClaimMailAttachments(std::move(req));
    response->set_ok(result.ok);
    response->set_idempotent_hit(result.idempotent_hit);
    response->set_should_apply_memory(result.should_apply_memory);
    response->set_error_code(result.error_code);
    response->set_message(result.message);
    response->set_attachment_state(result.attachment_state);
    response->set_mail_row_version(result.mail_row_version);
    response->set_asset_version(result.asset_version);
    response->set_claim_tx_id(result.claim_tx_id);
    response->set_asset_version_at_claim(result.asset_version_at_claim);
    response->set_receipt_verifiable(result.receipt_verifiable);
    for (const auto &g : result.grants) {
        auto *out = response->add_grants();
        out->set_asset_id(g.asset_id);
        out->set_count(g.count);
    }
}

void GameDbServiceImpl::LookupAccount(::google::protobuf::RpcController *controller,
                                      const ::gdb::LookupAccountReq *request,
                                      ::gdb::LookupAccountRsp *response,
                                      ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->player_id() == 0) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        response->set_message("player_id required");
        return;
    }

    if (!PlayerAccountStore::Instance().Available())
        PlayerAccountStore::Instance().EnsureTable();
    AccountAuthRow row;
    if (!PlayerAccountStore::Instance().LoadAuth(request->player_id(), &row)) {
        response->set_ok(false);
        response->set_error_code("DB_ERROR");
        response->set_message("load auth failed");
        return;
    }
    response->set_ok(true);
    response->set_exists(row.exists);
    response->set_banned(row.banned);
    response->set_account_id(row.account_id ? row.account_id : request->player_id());
    response->set_player_id(request->player_id());
    response->set_password_hash(row.password_hash);
    response->set_password_salt(row.password_salt);
    response->set_password_iters(row.password_iters);
    response->set_has_password(row.has_password);
    response->set_device_matches(!row.device_id.empty() && row.device_id != "unity-dev" &&
                                 row.device_id == request->device_id());
    response->set_message(row.exists ? "ok" : "not found");
    if (!row.exists)
        response->set_error_code("ACCOUNT_NOT_FOUND");
}

void GameDbServiceImpl::RegisterAccount(::google::protobuf::RpcController *controller,
                                        const ::gdb::RegisterAccountReq *request,
                                        ::gdb::RegisterAccountRsp *response,
                                        ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->device_id().empty() || request->password_hash().empty() ||
        request->password_salt().empty() || request->password_iters() <= 0) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        response->set_message("device_id and password hash fields required");
        return;
    }
    uint64_t player_id = 0;
    std::string err;
    bool replayed = false;
    if (!PlayerAccountStore::Instance().RegisterWithPasswordIdempotent(
            request->device_id(), request->display_name(), request->password_hash(),
            request->password_salt(), request->password_iters(), request->idempotency_key(),
            &player_id, &err, &replayed)) {
        response->set_ok(false);
        response->set_error_code("REGISTER_FAILED");
        response->set_message(err);
        return;
    }
    response->set_ok(true);
    response->set_message(replayed ? "ok replay" : "ok");
    response->set_player_id(player_id);
    response->set_account_id(player_id);
}

void GameDbServiceImpl::HandleGameFrame(::google::protobuf::RpcController *controller,
                                        const ::gdb::HandleGameFrameReq *request,
                                        ::gdb::HandleGameFrameRsp *response,
                                        ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->request_payload().empty()) {
        response->set_ok(false);
        response->set_message("empty payload");
        return;
    }
    std::string out;
    const bool ok = gameproto::HandleFrame(request->request_payload(), &out);
    response->set_ok(ok);
    response->set_message(ok ? "ok" : "handle_frame_failed");
    if (!out.empty())
        response->set_response_frame(out);
}

void GameDbServiceImpl::FriendOp(::google::protobuf::RpcController *controller,
                                 const ::gdb::FriendOpReq *request, ::gdb::FriendOpRsp *response,
                                 ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request) {
        response->set_ok(false);
        response->set_error_code("ERR_INVALID_ARGUMENT");
        response->set_message("null request");
        return;
    }
    FriendStore::Instance().Execute(*request, response);
}
