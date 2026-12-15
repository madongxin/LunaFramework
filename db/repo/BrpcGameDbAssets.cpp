/** 玩家资产读写与结果查询。保留每个调用原有的选点、回查与返回顺序。 */
#include "BrpcGameDbRepository.h"
#include <brpc/channel.h>
#include <brpc/controller.h>
#include "Logging.h"
#include "OpsMetrics.h"

bool BrpcGameDbRepository::LoadPlayer(uint64_t player_id, uint64_t *asset_version, bool *exists,
                                      std::string *err) {
    const size_t n = channel_count();
    for (size_t i = 0; i < n; ++i) {
        auto ch = ChannelAt((static_cast<size_t>(player_id) + i) % n);
        if (!ch)
            continue;
        gdb::LoadPlayerReq req;
        gdb::LoadPlayerRsp rsp;
        brpc::Controller cntl;
        req.set_player_id(player_id);
        gdb::GameDbService_Stub stub(ch.get());
        stub.LoadPlayer(&cntl, &req, &rsp, nullptr);
        if (cntl.Failed()) {
            if (err)
                *err = cntl.ErrorText();
            continue;
        }
        if (!rsp.ok()) {
            if (err)
                *err = rsp.message();
            return false;
        }
        if (asset_version)
            *asset_version = rsp.asset_version();
        if (exists)
            *exists = rsp.exists();
        return true;
    }
    if (err && err->empty())
        *err = "gamedb unavailable";
    return false;
}

bool BrpcGameDbRepository::LoadInventory(uint64_t player_id, std::map<uint32_t, uint32_t> *bag,
                                         uint64_t *version, std::string *err) {
    if (!bag)
        return false;
    const size_t n = channel_count();
    for (size_t i = 0; i < n; ++i) {
        auto ch = ChannelAt((static_cast<size_t>(player_id) + i) % n);
        if (!ch)
            continue;
        gdb::LoadInventoryReq req;
        gdb::LoadInventoryRsp rsp;
        brpc::Controller cntl;
        req.set_player_id(player_id);
        gdb::GameDbService_Stub stub(ch.get());
        stub.LoadInventory(&cntl, &req, &rsp, nullptr);
        if (cntl.Failed()) {
            if (err)
                *err = cntl.ErrorText();
            continue;
        }
        if (!rsp.ok()) {
            if (err)
                *err = rsp.message();
            return false;
        }
        bag->clear();
        for (int j = 0; j < rsp.bag_size(); ++j)
            (*bag)[rsp.bag(j).item_id()] = rsp.bag(j).count();
        if (version)
            *version = rsp.asset_version();
        return true;
    }
    if (err && err->empty())
        *err = "gamedb unavailable";
    return false;
}

bool BrpcGameDbRepository::QueryOperationResult(uint64_t player_id,
                                                const std::string &idempotency_key,
                                                const std::string &operation_type, bool *found,
                                                bool *completed_ok, bool *idempotent_hit,
                                                uint64_t *asset_version, uint32_t *remain_count,
                                                std::string *err, std::string *status) {
    const size_t n = channel_count();
    for (size_t i = 0; i < n; ++i) {
        auto ch = ChannelAt((static_cast<size_t>(player_id) + i) % n);
        if (!ch)
            continue;
        gdb::QueryOperationResultReq req;
        gdb::QueryOperationResultRsp rsp;
        brpc::Controller cntl;
        req.set_player_id(player_id);
        req.set_idempotency_key(idempotency_key);
        req.set_operation_type(operation_type);
        gdb::GameDbService_Stub stub(ch.get());
        stub.QueryOperationResult(&cntl, &req, &rsp, nullptr);
        if (cntl.Failed()) {
            if (err)
                *err = cntl.ErrorText();
            continue;
        }
        if (!rsp.ok()) {
            if (err)
                *err = rsp.message();
            continue;
        }
        if (found)
            *found = rsp.found();
        if (completed_ok)
            *completed_ok = rsp.completed_ok();
        if (idempotent_hit)
            *idempotent_hit = rsp.idempotent_hit();
        if (asset_version)
            *asset_version = rsp.asset_version();
        if (remain_count)
            *remain_count = rsp.remain_count();
        if (status) {
            if (!rsp.status().empty())
                *status = rsp.status();
            else if (!rsp.found())
                *status = "NOT_FOUND";
            else if (rsp.completed_ok())
                *status = "SUCCEEDED";
            else if (rsp.error_code() == "IN_PROGRESS")
                *status = "IN_PROGRESS";
            else
                *status = "FAILED";
        }
        return true;
    }
    if (err && err->empty())
        *err = "gamedb query unavailable";
    return false;
}

bool BrpcGameDbRepository::FillMutationFromQuery(uint64_t player_id,
                                                 const std::string &idempotency_key,
                                                 const std::string &mutation_type,
                                                 AssetMutationResult *out) {
    bool found = false;
    bool completed_ok = false;
    bool idempotent_hit = false;
    uint64_t ver = 0;
    uint32_t remain = 0;
    std::string err;
    std::string status;
    if (!QueryOperationResult(player_id, idempotency_key, mutation_type, &found, &completed_ok,
                              &idempotent_hit, &ver, &remain, &err, &status))
        return false;
    if (!found || status == "NOT_FOUND")
        return false;
    if (status == "IN_PROGRESS") {
        out->ok = false;
        out->idempotent_hit = true;
        out->unknown_result = true;
        out->error_code = "IN_PROGRESS";
        out->message = "operation still in progress";
        out->asset_version = ver;
        out->remain_count = remain;
        return true;
    }
    out->ok = completed_ok || status == "SUCCEEDED";
    out->idempotent_hit = idempotent_hit || out->ok;
    out->unknown_result = false;
    out->asset_version = ver;
    out->remain_count = remain;
    out->error_code = out->ok ? "" : (err.empty() ? "OPERATION_FAILED" : err);
    out->message = out->ok ? "recovered_from_query" : "operation recorded as failed";
    return true;
}

bool BrpcGameDbRepository::ApplyAssetMutation(uint64_t player_id,
                                              const std::string &idempotency_key,
                                              uint64_t expected_version,
                                              const std::string &mutation_type, uint32_t item_id,
                                              uint32_t count, const std::string &trace_id,
                                              AssetMutationResult *out) {
    if (!out)
        return false;
    *out = AssetMutationResult{};
    const size_t n = channel_count();
    if (n == 0) {
        out->error_code = "GAMEDB_UNAVAILABLE";
        out->message = "gamedb channel missing";
        return false;
    }

    gdb::AssetMutationReq req;
    req.set_player_id(player_id);
    req.set_idempotency_key(idempotency_key);
    req.set_expected_version(expected_version);
    req.set_mutation_type(mutation_type);
    req.set_item_id(item_id);
    req.set_count(count);
    const std::string eff_trace =
        !trace_id.empty() ? trace_id : std::string(GetLogTraceId() ? GetLogTraceId() : "");
    req.set_trace_id(eff_trace);

    // 只处理已查到的幂等结果。查询时机和是否继续尝试下一个节点仍由调用处决定。
    const auto finishRecoveredMutation = [out]() {
        if (out->unknown_result) {
            OpsMetrics::Instance().IncGamedbUnknownResult();
            return false;
        }
        return out->ok;
    };

    bool saw_rpc_fail = false;
    std::string last_rpc_err;
    for (size_t i = 0; i < n; ++i) {
        auto ch = ChannelAt((static_cast<size_t>(player_id) + i) % n);
        if (!ch)
            continue;
        gdb::AssetMutationRsp rsp;
        brpc::Controller cntl;
        gdb::GameDbService_Stub stub(ch.get());
        stub.ApplyAssetMutation(&cntl, &req, &rsp, nullptr);
        if (cntl.Failed()) {
            saw_rpc_fail = true;
            last_rpc_err = cntl.ErrorText();
            // 未知结果：先查幂等记录再决定是否换节点重试
            if (FillMutationFromQuery(player_id, idempotency_key, mutation_type, out)) {
                return finishRecoveredMutation();
            }
            continue;
        }
        out->ok = rsp.ok();
        out->idempotent_hit = rsp.idempotent_hit();
        out->error_code = rsp.error_code();
        out->message = rsp.message();
        out->asset_version = rsp.asset_version();
        out->remain_count = rsp.remain_count();
        return out->ok;
    }

    if (saw_rpc_fail && FillMutationFromQuery(player_id, idempotency_key, mutation_type, out)) {
        return finishRecoveredMutation();
    }

    out->unknown_result = saw_rpc_fail;
    out->error_code = saw_rpc_fail ? "UNKNOWN_RESULT" : "GAMEDB_UNAVAILABLE";
    out->message = saw_rpc_fail ? last_rpc_err : "gamedb unavailable";
    if (saw_rpc_fail)
        OpsMetrics::Instance().IncGamedbUnknownResult();
    return false;
}

bool BrpcGameDbRepository::SavePlayerSnapshot(uint64_t player_id, uint64_t expected_version,
                                              const std::map<uint32_t, uint32_t> &bag,
                                              const std::string &idempotency_key,
                                              uint64_t *new_version, std::string *err) {
    const size_t n = channel_count();
    if (n == 0) {
        if (err)
            *err = "gamedb channel missing";
        return false;
    }
    gdb::SavePlayerSnapshotReq req;
    req.set_player_id(player_id);
    req.set_expected_version(expected_version);
    req.set_idempotency_key(idempotency_key);
    for (const auto &kv : bag) {
        auto *e = req.add_bag();
        e->set_item_id(kv.first);
        e->set_count(kv.second);
    }

    bool saw_rpc_fail = false;
    std::string last_err;
    for (size_t i = 0; i < n; ++i) {
        auto ch = ChannelAt((static_cast<size_t>(player_id) + i) % n);
        if (!ch)
            continue;
        gdb::SavePlayerSnapshotRsp rsp;
        brpc::Controller cntl;
        gdb::GameDbService_Stub stub(ch.get());
        stub.SavePlayerSnapshot(&cntl, &req, &rsp, nullptr);
        if (cntl.Failed()) {
            saw_rpc_fail = true;
            last_err = cntl.ErrorText();
            bool found = false, cok = false, ih = false;
            uint64_t ver = 0;
            uint32_t remain = 0;
            std::string qerr;
            if (QueryOperationResult(player_id, idempotency_key, "SAVE_SNAPSHOT", &found, &cok, &ih,
                                     &ver, &remain, &qerr) &&
                found) {
                if (cok && new_version)
                    *new_version = ver;
                return cok;
            }
            continue;
        }
        if (!rsp.ok()) {
            if (err)
                *err = rsp.error_code().empty() ? rsp.message() : rsp.error_code();
            return false;
        }
        if (new_version)
            *new_version = rsp.asset_version();
        return true;
    }
    if (err)
        *err = saw_rpc_fail ? ("UNKNOWN_RESULT: " + last_err) : "gamedb unavailable";
    return false;
}

bool BrpcGameDbRepository::FlushPlayer(uint64_t player_id, const std::string &reason,
                                       uint64_t *version, std::string *err) {
    const size_t n = channel_count();
    for (size_t i = 0; i < n; ++i) {
        auto ch = ChannelAt((static_cast<size_t>(player_id) + i) % n);
        if (!ch)
            continue;
        gdb::FlushPlayerReq req;
        gdb::FlushPlayerRsp rsp;
        brpc::Controller cntl;
        req.set_player_id(player_id);
        req.set_reason(reason);
        gdb::GameDbService_Stub stub(ch.get());
        stub.FlushPlayer(&cntl, &req, &rsp, nullptr);
        if (cntl.Failed()) {
            if (err)
                *err = cntl.ErrorText();
            continue;
        }
        if (!rsp.ok()) {
            if (err)
                *err = rsp.message();
            return false;
        }
        if (version)
            *version = rsp.asset_version();
        return true;
    }
    if (err && err->empty())
        *err = "gamedb unavailable";
    return false;
}
