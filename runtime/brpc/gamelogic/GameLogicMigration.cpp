/**
 * @file GameLogicMigration.cpp
 * @brief 玩家冻结与迁移快照的校验、导出和导入。
 */
#include "GameLogicServiceImpl.h"
#include "GameLogicServiceInternal.h"

#include "GameLogic.h"
#include "Logging.h"
#include "MapInstanceRegistry.h"
#include "MapRuntime.h"
#include "PlayerSerialQueue.h"
#include "game.pb.h"

#include <brpc/controller.h>
#include <cstdio>
#include <map>

using game_logic_service_internal::BoundPlayer;
using game_logic_service_internal::FenceOk;
using game_logic_service_internal::g_bound;
using game_logic_service_internal::g_bound_mu;

namespace {

std::string FnvChecksum(const std::string &raw) {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : raw) {
        h ^= c;
        h *= 1099511628211ull;
    }
    char buf[20];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

std::string ChecksumRuntimeState(const glrpc::PlayerRuntimeState &st) {
    std::string raw;
    st.SerializeToString(&raw);
    return FnvChecksum(raw);
}

}  // namespace

void GameLogicServiceImpl::FreezePlayer(::google::protobuf::RpcController *controller,
                                        const ::glrpc::FreezePlayerRequest *request,
                                        ::glrpc::FreezePlayerResponse *response,
                                        ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->player_id() == 0) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        return;
    }
    std::string err;
    if (!FenceOk(request->player_id(), request->session_id(), request->fence_token(), 0, &err)) {
        response->set_ok(false);
        response->set_error_code("FENCE_REJECT");
        response->set_message(err);
        return;
    }
    // 串行队列屏障：入队后排在冻结前 Dispatch 之后执行，再拒绝新写
    const uint64_t pid = request->player_id();
    const std::string transfer_id = request->transfer_id();
    done_guard.release();
    auto *rsp = response;
    auto *closure = done;
    if (!PlayerSerialQueue::Instance().TryPost(pid, [pid, transfer_id, rsp, closure]() {
            brpc::ClosureGuard g(closure);
            std::lock_guard<std::mutex> lk(g_bound_mu);
            auto it = g_bound.find(pid);
            if (it == g_bound.end()) {
                rsp->set_ok(false);
                rsp->set_error_code("NOT_BOUND");
                rsp->set_message("player not bound");
                return;
            }
            if (it->second.frozen &&
                (transfer_id.empty() || it->second.transfer_id == transfer_id)) {
                rsp->set_ok(true);
                rsp->set_message("already frozen");
                return;
            }
            it->second.frozen = true;
            if (!transfer_id.empty())
                it->second.transfer_id = transfer_id;
            GameLogic::Instance().SetAoiHold(pid, true);
            rsp->set_ok(true);
            rsp->set_message("frozen");
            LOG_INFO << "FreezePlayer ok player_id=" << pid << " transfer=" << transfer_id;
        })) {
        brpc::ClosureGuard g(closure);
        rsp->set_ok(false);
        rsp->set_error_code("ERR_OVERLOAD");
        rsp->set_message("player serial queue full");
    }
}

void GameLogicServiceImpl::ExportPlayerSnapshot(::google::protobuf::RpcController *controller,
                                                const ::glrpc::ExportPlayerSnapshotRequest *request,
                                                ::glrpc::ExportPlayerSnapshotResponse *response,
                                                ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->player_id() == 0) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        return;
    }
    std::string err;
    if (!FenceOk(request->player_id(), request->session_id(), request->fence_token(), 0, &err)) {
        response->set_ok(false);
        response->set_error_code("FENCE_REJECT");
        response->set_message(err);
        return;
    }
    const auto req_copy = *request;
    const uint64_t pid = request->player_id();
    done_guard.release();
    auto *rsp = response;
    auto *closure = done;
    if (!PlayerSerialQueue::Instance().TryPost(pid, [req_copy, rsp, closure]() {
            brpc::ClosureGuard g(closure);
            BoundPlayer bp;
            {
                std::lock_guard<std::mutex> lk(g_bound_mu);
                auto it = g_bound.find(req_copy.player_id());
                if (it == g_bound.end()) {
                    rsp->set_ok(false);
                    rsp->set_error_code("NOT_BOUND");
                    rsp->set_message("player not bound");
                    return;
                }
                const bool reconnect_snap =
                    req_copy.transfer_id().find("reconnect") != std::string::npos;
                if (!it->second.frozen && !reconnect_snap) {
                    rsp->set_ok(false);
                    rsp->set_error_code("NOT_FROZEN");
                    rsp->set_message("export requires freeze");
                    return;
                }
                bp = it->second;
            }
            std::map<uint32_t, uint32_t> bag;
            std::map<uint32_t, int64_t> cds;
            uint64_t asset_ver = 0;
            if (!GameLogic::Instance().ExportRuntimeState(req_copy.player_id(), &bag, &cds,
                                                          &asset_ver)) {
                rsp->set_ok(false);
                rsp->set_error_code("EXPORT_FAILED");
                rsp->set_message("runtime export failed");
                return;
            }
            auto *snap = rsp->mutable_snapshot();
            snap->set_player_id(req_copy.player_id());
            snap->set_session_id(bp.session_id);
            snap->set_fence_token(bp.fence_token);
            snap->set_generation(bp.generation);
            snap->set_source_gamelogic_id(MapInstanceRegistry::Instance().local_instance_id());
            snap->set_target_gamelogic_id(req_copy.target_gamelogic_id());
            snap->set_source_map_instance_id(bp.map_instance_id);
            snap->set_target_map_instance_id(req_copy.target_map_instance_id());
            snap->set_target_owner_epoch(req_copy.target_owner_epoch());
            snap->set_route_version(bp.route_version);
            snap->set_snapshot_version(1);
            snap->set_transfer_id(req_copy.transfer_id());
            auto *st = snap->mutable_state();
            st->set_last_client_seq(bp.last_client_seq);
            st->set_asset_version(asset_ver);
            for (const auto &kv : bag) {
                if (kv.second == 0)
                    continue;
                auto *e = st->add_bag();
                e->set_item_id(kv.first);
                e->set_count(kv.second);
            }
            for (const auto &kv : cds) {
                auto *e = st->add_skill_cds();
                e->set_skill_id(kv.first);
                e->set_cd_until_ms(kv.second);
            }
            snap->set_checksum(ChecksumRuntimeState(*st));
            game::FullStateSnapshotRsp pub;
            if (GameLogic::Instance().BuildFullStateSnapshot(req_copy.player_id(), 0, &pub) &&
                pub.ok()) {
                std::string bytes;
                if (pub.SerializeToString(&bytes))
                    rsp->set_public_full_snapshot(bytes);
            }
            rsp->set_ok(true);
            rsp->set_message("exported");
            LOG_INFO << "ExportPlayerSnapshot player=" << req_copy.player_id()
                     << " transfer=" << req_copy.transfer_id() << " bag=" << st->bag_size()
                     << " client_seq=" << bp.last_client_seq;
        })) {
        brpc::ClosureGuard g(closure);
        rsp->set_ok(false);
        rsp->set_error_code("ERR_OVERLOAD");
        rsp->set_message("player serial queue full");
    }
}

void GameLogicServiceImpl::ImportPlayerSnapshot(::google::protobuf::RpcController *controller,
                                                const ::glrpc::ImportPlayerSnapshotRequest *request,
                                                ::glrpc::ImportPlayerSnapshotResponse *response,
                                                ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || !request->has_snapshot() || request->snapshot().player_id() == 0) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        return;
    }
    const auto req_copy = *request;
    const uint64_t pid = request->snapshot().player_id();
    done_guard.release();
    auto *rsp = response;
    auto *closure = done;
    if (!PlayerSerialQueue::Instance().TryPost(pid, [req_copy, rsp, closure]() {
            brpc::ClosureGuard g(closure);
            const auto &snap = req_copy.snapshot();
            if (!snap.target_gamelogic_id().empty() &&
                snap.target_gamelogic_id() != MapInstanceRegistry::Instance().local_instance_id()) {
                rsp->set_ok(false);
                rsp->set_error_code("ERR_WRONG_GAMELOGIC_OWNER");
                rsp->set_message("import target mismatch");
                return;
            }
            const std::string expect = ChecksumRuntimeState(snap.state());
            if (!snap.checksum().empty() && snap.checksum() != expect) {
                rsp->set_ok(false);
                rsp->set_error_code("CHECKSUM_MISMATCH");
                rsp->set_message("snapshot checksum mismatch");
                return;
            }
            {
                std::lock_guard<std::mutex> lk(g_bound_mu);
                auto it = g_bound.find(snap.player_id());
                if (it == g_bound.end()) {
                    rsp->set_ok(false);
                    rsp->set_error_code("NOT_BOUND");
                    rsp->set_message("import requires Bind/Prepare first");
                    return;
                }
                if (!it->second.last_import_checksum.empty() &&
                    it->second.last_import_checksum == snap.checksum()) {
                    rsp->set_ok(true);
                    rsp->set_already_applied(true);
                    rsp->set_message("import idempotent");
                    GameLogic::Instance().SetAoiHold(snap.player_id(), false);
                    return;
                }
            }
            std::map<uint32_t, uint32_t> bag;
            std::map<uint32_t, int64_t> cds;
            for (const auto &e : snap.state().bag())
                bag[e.item_id()] = e.count();
            for (const auto &e : snap.state().skill_cds())
                cds[e.skill_id()] = e.cd_until_ms();
            if (!GameLogic::Instance().ImportRuntimeState(snap.player_id(), bag, cds,
                                                          snap.state().asset_version())) {
                rsp->set_ok(false);
                rsp->set_error_code("IMPORT_FAILED");
                return;
            }
            {
                std::lock_guard<std::mutex> lk(g_bound_mu);
                auto it = g_bound.find(snap.player_id());
                if (it != g_bound.end()) {
                    const bool reconnect =
                        snap.transfer_id().find("reconnect") != std::string::npos;
                    it->second.last_client_seq = reconnect ? 0 : snap.state().last_client_seq();
                    if (reconnect)
                        it->second.last_response_frame.clear();
                    it->second.last_import_checksum =
                        snap.checksum().empty() ? expect : snap.checksum();
                    it->second.frozen = false;
                    if (!snap.transfer_id().empty())
                        it->second.transfer_id = snap.transfer_id();
                    if (snap.target_map_instance_id() != 0)
                        it->second.map_instance_id = snap.target_map_instance_id();
                    if (snap.target_owner_epoch() != 0)
                        it->second.map_owner_epoch = snap.target_owner_epoch();
                }
            }
            const bool reconnect_snap = snap.transfer_id().find("reconnect") != std::string::npos;
            if (reconnect_snap)
                MapRuntime::Instance().ResetClientSeq(snap.player_id());
            GameLogic::Instance().SetAoiHold(snap.player_id(), false);
            rsp->set_ok(true);
            rsp->set_already_applied(false);
            rsp->set_message("imported");
            LOG_INFO << "ImportPlayerSnapshot player=" << snap.player_id()
                     << " transfer=" << snap.transfer_id()
                     << " client_seq=" << snap.state().last_client_seq();
        })) {
        brpc::ClosureGuard g(closure);
        rsp->set_ok(false);
        rsp->set_error_code("ERR_OVERLOAD");
        rsp->set_message("player serial queue full");
    }
}
