/** 资产 RPC 入口。提交后的故障注入仍只在原变更路径执行。 */
#include "GameDbServiceImpl.h"

#include "FailpointEnvConfig.h"
#include "GameDbAssetStore.h"
#include "Logging.h"
#include "TraceContext.h"

#include <brpc/controller.h>
#include <cstdlib>
#include <map>
#include <unistd.h>

void GameDbServiceImpl::LoadPlayer(::google::protobuf::RpcController *controller,
                                   const ::gdb::LoadPlayerReq *request,
                                   ::gdb::LoadPlayerRsp *response,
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
    uint64_t ver = 0;
    bool exists = false;
    if (!GameDbAssetStore::Instance().LoadMeta(request->player_id(), &ver, &exists)) {
        response->set_ok(false);
        response->set_error_code("DB_UNAVAILABLE");
        response->set_message("load meta failed");
        return;
    }
    response->set_ok(true);
    response->set_player_id(request->player_id());
    response->set_exists(exists);
    response->set_asset_version(exists ? ver : 0);
    response->set_message("ok");
}

void GameDbServiceImpl::LoadInventory(::google::protobuf::RpcController *controller,
                                      const ::gdb::LoadInventoryReq *request,
                                      ::gdb::LoadInventoryRsp *response,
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
    std::map<uint32_t, uint32_t> bag;
    uint64_t ver = 0;
    if (!GameDbAssetStore::Instance().LoadInventory(request->player_id(), &bag, &ver)) {
        response->set_ok(false);
        response->set_error_code("DB_UNAVAILABLE");
        response->set_message("load inventory failed");
        return;
    }
    response->set_ok(true);
    response->set_player_id(request->player_id());
    response->set_asset_version(ver);
    response->set_message("ok");
    for (const auto &kv : bag) {
        auto *e = response->add_bag();
        e->set_item_id(kv.first);
        e->set_count(kv.second);
    }
}

void GameDbServiceImpl::ApplyAssetMutation(::google::protobuf::RpcController *controller,
                                           const ::gdb::AssetMutationReq *request,
                                           ::gdb::AssetMutationRsp *response,
                                           ::google::protobuf::Closure *done) {
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        return;
    }
    auto *cntl = static_cast<brpc::Controller *>(controller);
    const std::string incoming_trace =
        !request->trace_id().empty()
            ? request->trace_id()
            : (cntl ? luna::TraceContext::DecodeAttachment(cntl->request_attachment().to_string())
                    : std::string());
    luna::ScopedTrace tr(incoming_trace, "gdb", request->player_id());
    GameDbAssetStore::MutationResult r;
    if (!GameDbAssetStore::Instance().ApplyMutation(
            request->player_id(), request->idempotency_key(), request->expected_version(),
            request->mutation_type(), request->item_id(), request->count(), &r)) {
        response->set_ok(false);
        response->set_idempotent_hit(r.idempotent_hit);
        response->set_error_code(r.error_code.empty() ? "MUTATION_FAILED" : r.error_code);
        response->set_message(r.message);
        response->set_asset_version(r.asset_version);
        response->set_remain_count(r.remain_count);
        return;
    }
    // 测试 failpoint：提交后、响应前延迟/退出（正式环境勿设）
    if (const int ms = FailpointDelayMsFromEnv())
        ::usleep(static_cast<useconds_t>(ms) * 1000);
    if (FailpointAbortAfterCommitFromEnv()) {
        LOG_ERROR << "FAILPOINT abort after commit player=" << request->player_id();
        ::_exit(97);
    }
    response->set_ok(true);
    response->set_idempotent_hit(r.idempotent_hit);
    response->set_message(r.message);
    response->set_asset_version(r.asset_version);
    response->set_remain_count(r.remain_count);
}

void GameDbServiceImpl::SavePlayerSnapshot(::google::protobuf::RpcController *controller,
                                           const ::gdb::SavePlayerSnapshotReq *request,
                                           ::gdb::SavePlayerSnapshotRsp *response,
                                           ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->player_id() == 0) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        return;
    }
    std::map<uint32_t, uint32_t> bag;
    for (int i = 0; i < request->bag_size(); ++i)
        bag[request->bag(i).item_id()] = request->bag(i).count();
    GameDbAssetStore::SnapshotResult sr;
    if (!GameDbAssetStore::Instance().SaveSnapshot(request->player_id(),
                                                   request->expected_version(), bag,
                                                   request->idempotency_key(), &sr)) {
        response->set_ok(false);
        response->set_idempotent_hit(sr.idempotent_hit);
        response->set_error_code(sr.error_code.empty() ? "SAVE_FAILED" : sr.error_code);
        response->set_message(sr.message.empty() ? sr.error_code : sr.message);
        response->set_asset_version(sr.asset_version);
        return;
    }
    response->set_ok(true);
    response->set_idempotent_hit(sr.idempotent_hit);
    response->set_asset_version(sr.asset_version);
    response->set_message(sr.message.empty() ? "ok" : sr.message);
}

void GameDbServiceImpl::QueryOperationResult(::google::protobuf::RpcController *controller,
                                             const ::gdb::QueryOperationResultReq *request,
                                             ::gdb::QueryOperationResultRsp *response,
                                             ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->player_id() == 0 || request->idempotency_key().empty()) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        return;
    }
    GameDbAssetStore::OperationQuery q;
    if (!GameDbAssetStore::Instance().QueryOperationResult(
            request->player_id(), request->idempotency_key(), request->operation_type(), &q)) {
        response->set_ok(false);
        response->set_error_code("QUERY_FAILED");
        response->set_message("query failed");
        return;
    }
    response->set_ok(true);
    response->set_found(q.found);
    response->set_completed_ok(q.completed_ok);
    response->set_error_code(q.error_code);
    response->set_message(q.message);
    response->set_asset_version(q.asset_version);
    response->set_remain_count(q.remain_count);
    response->set_request_hash(q.request_hash);
    response->set_status(q.status.empty()
                             ? (q.found ? (q.completed_ok ? "SUCCEEDED" : "FAILED") : "NOT_FOUND")
                             : q.status);
}

void GameDbServiceImpl::FlushPlayer(::google::protobuf::RpcController *controller,
                                    const ::gdb::FlushPlayerReq *request,
                                    ::gdb::FlushPlayerRsp *response,
                                    ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->player_id() == 0) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        return;
    }
    (void)request->reason();
    uint64_t ver = 0;
    bool exists = false;
    if (!GameDbAssetStore::Instance().LoadMeta(request->player_id(), &ver, &exists)) {
        response->set_ok(false);
        response->set_error_code("DB_UNAVAILABLE");
        response->set_message("flush meta failed");
        return;
    }
    response->set_ok(true);
    response->set_asset_version(exists ? ver : 0);
    response->set_message("flushed");
}
