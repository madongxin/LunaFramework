/**
 * @file BrpcGameDbRepository.cpp
 * @brief brpc Channel 调用远端 GameDB RPC
 */

#include "BrpcGameDbRepository.h"

#include "BrpcSslUtil.h"
#include "GameDbRepository.h"
#include "LunaServerPaths.h"
#include "GatewayConfigPath.h"
#include "IGameDbRepository.h"
#include "Logging.h"
#include "gamedb.pb.h"

#include <brpc/callback.h>
#include <brpc/channel.h>
#include <brpc/controller.h>

#include <atomic>
#include <utility>

/** 进程单例 */
BrpcGameDbRepository &BrpcGameDbRepository::Instance() {
    static BrpcGameDbRepository g;
    return g;
}

std::shared_ptr<const GameDbChannelSnapshot> BrpcGameDbRepository::Current() const {
    return std::atomic_load_explicit(&snap_, std::memory_order_acquire);
}

void BrpcGameDbRepository::Publish(std::shared_ptr<GameDbChannelSnapshot> next) {
    if (!next)
        return;
    next->version = version_.fetch_add(1, std::memory_order_relaxed) + 1;
    std::atomic_store_explicit(&snap_,
                               std::shared_ptr<const GameDbChannelSnapshot>(std::move(next)),
                               std::memory_order_release);
}

bool BrpcGameDbRepository::started() const { return started_.load(std::memory_order_relaxed); }

bool BrpcGameDbRepository::Init(const std::string &addr, int timeout_ms) {
    if (addr.empty())
        return false;
    return Init(std::vector<std::string>{addr}, timeout_ms);
}

bool BrpcGameDbRepository::Init(const std::vector<std::string> &addrs, int timeout_ms) {
    if (addrs.empty())
        return false;
    timeout_ms_ = timeout_ms > 0 ? timeout_ms : 3000;
    if (!ApplySnapshot(addrs))
        return false;
    GameDbRepository::Set(this);
    started_.store(true, std::memory_order_relaxed);
    LOG_INFO << "BrpcGameDbRepository ready channels=" << channel_count();
    return true;
}

/** 热更新 Channel 列表；空列表保留现有 */
bool BrpcGameDbRepository::ApplySnapshot(const std::vector<std::string> &addrs) {
    if (addrs.empty()) {
        LOG_WARN << "BrpcGameDbRepository: ignore empty ApplySnapshot";
        return started();
    }
    BrpcSslUtil::SslFiles ssl;
    BrpcSslUtil::LoadFromCnf(GatewayConfigPath::Cnf(), &ssl);
    if (!ssl.enable) {
        std::string gamedb_cnf = "../config/gamedb.cnf";
        std::string resolved;
        if (LunaServerPaths::ResolveProjectSubdir("config/gamedb.cnf", &resolved))
            gamedb_cnf = resolved;
        BrpcSslUtil::LoadFromCnf(gamedb_cnf, &ssl);
    }

    auto prev = Current();
    auto next = std::make_shared<GameDbChannelSnapshot>();
    next->channels.reserve(addrs.size());
    next->addrs.reserve(addrs.size());
    for (const auto &addr : addrs) {
        if (addr.empty())
            continue;
        std::shared_ptr<brpc::Channel> ch;
        if (prev) {
            for (size_t i = 0; i < prev->addrs.size(); ++i) {
                if (prev->addrs[i] == addr && i < prev->channels.size() && prev->channels[i]) {
                    ch = prev->channels[i];
                    break;
                }
            }
        }
        if (!ch) {
            ch = std::make_shared<brpc::Channel>();
            brpc::ChannelOptions opt;
            opt.protocol = "baidu_std";
            opt.timeout_ms = timeout_ms_;
            opt.max_retry = 0;  // 非幂等写禁止框架重试
            if (BrpcSslUtil::ApplyChannel(&opt, ssl))
                LOG_INFO << "BrpcGameDbRepository SSL enabled";
            if (ch->Init(addr.c_str(), &opt) != 0) {
                LOG_ERROR << "BrpcGameDbRepository: Channel Init failed " << addr
                          << " (abort publish)";
                return false;
            }
            LOG_INFO << "BrpcGameDbRepository channel ready addr=" << addr;
        }
        next->channels.push_back(std::move(ch));
        next->addrs.push_back(addr);
    }
    if (next->channels.empty())
        return false;
    Publish(std::move(next));
    started_.store(true, std::memory_order_relaxed);
    return true;
}

size_t BrpcGameDbRepository::channel_count() const {
    auto s = Current();
    return s ? s->channels.size() : 0;
}

std::shared_ptr<brpc::Channel> BrpcGameDbRepository::ChannelForPlayer(uint64_t player_id) {
    auto s = Current();
    if (!s || s->channels.empty())
        return nullptr;
    const size_t idx = static_cast<size_t>(player_id % s->channels.size());
    return s->channels[idx];
}

std::shared_ptr<brpc::Channel> BrpcGameDbRepository::ChannelAt(size_t idx) {
    auto s = Current();
    if (!s || idx >= s->channels.size())
        return nullptr;
    return s->channels[idx];
}

bool BrpcGameDbRepository::Ping(int timeout_ms) {
    auto ch = ChannelAt(0);
    if (!ch)
        return false;
    gdb::LoadPlayerReq req;
    gdb::LoadPlayerRsp rsp;
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms > 0 ? timeout_ms : 800);
    req.set_player_id(0);
    gdb::GameDbService_Stub stub(ch.get());
    stub.LoadPlayer(&cntl, &req, &rsp, nullptr);
    return !cntl.Failed();
}

void BrpcGameDbRepository::Start(int) {}

void BrpcGameDbRepository::Stop() {
    Publish(std::make_shared<GameDbChannelSnapshot>());
    started_.store(false, std::memory_order_relaxed);
    if (GameDbRepository::Get() == this)
        GameDbRepository::Set(nullptr);
}

namespace {

struct ClaimMailAsyncCtx {
    std::shared_ptr<brpc::Channel> ch;
    IGameDbRepository::MailClaimDone done;
    brpc::Controller cntl;
    gdb::ClaimMailReq rpc_req;
    gdb::ClaimMailRsp rpc_rsp;
};

void OnClaimMailDone(ClaimMailAsyncCtx *ctx) {
    GameDbMailClaimResult out;
    if (!ctx) {
        return;
    }
    if (ctx->cntl.Failed()) {
        out.error_code = "INTERNAL_ERROR";
        out.message = std::string("rpc_failed: ") + ctx->cntl.ErrorText();
    } else {
        out.ok = ctx->rpc_rsp.ok();
        out.idempotent_hit = ctx->rpc_rsp.idempotent_hit();
        out.should_apply_memory = ctx->rpc_rsp.should_apply_memory();
        out.error_code = ctx->rpc_rsp.error_code();
        out.message = ctx->rpc_rsp.message();
        out.attachment_state = ctx->rpc_rsp.attachment_state();
        out.mail_row_version = ctx->rpc_rsp.mail_row_version();
        out.asset_version = ctx->rpc_rsp.asset_version();
        out.claim_tx_id = ctx->rpc_rsp.claim_tx_id();
        out.asset_version_at_claim = ctx->rpc_rsp.asset_version_at_claim();
        out.receipt_verifiable = ctx->rpc_rsp.receipt_verifiable();
        for (int i = 0; i < ctx->rpc_rsp.grants_size(); ++i) {
            GameDbGrantedItem g;
            g.asset_id = ctx->rpc_rsp.grants(i).asset_id();
            g.count = ctx->rpc_rsp.grants(i).count();
            out.grants.push_back(g);
        }
    }
    if (ctx->done)
        ctx->done(std::move(out));
    delete ctx;
}

}  // namespace

void BrpcGameDbRepository::ClaimMailAttachmentsAsync(GameDbMailClaimRequest req,
                                                     MailClaimDone done) {
    auto ch = ChannelForPlayer(req.player_id);
    if (!ch) {
        GameDbMailClaimResult out;
        out.error_code = "INTERNAL_ERROR";
        out.message = "gamedb channel missing";
        if (done)
            done(std::move(out));
        return;
    }
    // bRPC 在回调结束时 delete 这个 ctx，不能交给 unique_ptr。
    auto *ctx = new ClaimMailAsyncCtx();
    ctx->ch = std::move(ch);
    ctx->done = std::move(done);
    ctx->rpc_req.set_player_id(req.player_id);
    ctx->rpc_req.set_mail_id(req.mail_id);
    ctx->rpc_req.set_idempotency_key(req.idempotency_key);
    ctx->rpc_req.set_trace_id(req.trace_id);
    ctx->rpc_req.set_inventory_soft_cap(req.inventory_soft_cap);
    for (const auto &kv : req.bag_snapshot) {
        auto *e = ctx->rpc_req.add_bag_snapshot();
        e->set_item_id(kv.first);
        e->set_count(kv.second);
    }
    gdb::GameDbService_Stub stub(ctx->ch.get());
    stub.ClaimMailAttachments(&ctx->cntl, &ctx->rpc_req, &ctx->rpc_rsp,
                              brpc::NewCallback(&OnClaimMailDone, ctx));
}

GameDbMailClaimResult BrpcGameDbRepository::ClaimMailAttachments(GameDbMailClaimRequest req) {
    GameDbMailClaimResult out;
    auto ch = ChannelForPlayer(req.player_id);
    if (!ch) {
        out.error_code = "INTERNAL_ERROR";
        out.message = "gamedb channel missing";
        return out;
    }
    gdb::ClaimMailReq rpc_req;
    gdb::ClaimMailRsp rpc_rsp;
    brpc::Controller cntl;
    rpc_req.set_player_id(req.player_id);
    rpc_req.set_mail_id(req.mail_id);
    rpc_req.set_idempotency_key(req.idempotency_key);
    rpc_req.set_trace_id(req.trace_id);
    rpc_req.set_inventory_soft_cap(req.inventory_soft_cap);
    for (const auto &kv : req.bag_snapshot) {
        auto *e = rpc_req.add_bag_snapshot();
        e->set_item_id(kv.first);
        e->set_count(kv.second);
    }
    gdb::GameDbService_Stub stub(ch.get());
    stub.ClaimMailAttachments(&cntl, &rpc_req, &rpc_rsp, nullptr);
    if (cntl.Failed()) {
        out.error_code = "INTERNAL_ERROR";
        out.message = std::string("rpc_failed: ") + cntl.ErrorText();
        return out;
    }
    out.ok = rpc_rsp.ok();
    out.idempotent_hit = rpc_rsp.idempotent_hit();
    out.should_apply_memory = rpc_rsp.should_apply_memory();
    out.error_code = rpc_rsp.error_code();
    out.message = rpc_rsp.message();
    out.attachment_state = rpc_rsp.attachment_state();
    out.mail_row_version = rpc_rsp.mail_row_version();
    out.asset_version = rpc_rsp.asset_version();
    out.claim_tx_id = rpc_rsp.claim_tx_id();
    out.asset_version_at_claim = rpc_rsp.asset_version_at_claim();
    out.receipt_verifiable = rpc_rsp.receipt_verifiable();
    for (int i = 0; i < rpc_rsp.grants_size(); ++i) {
        GameDbGrantedItem g;
        g.asset_id = rpc_rsp.grants(i).asset_id();
        g.count = rpc_rsp.grants(i).count();
        out.grants.push_back(g);
    }
    return out;
}

bool BrpcGameDbRepository::HandleGameFrame(uint64_t player_id, const std::string &request_payload,
                                           std::string *response_frame, std::string *err) {
    if (!response_frame)
        return false;
    const size_t n = channel_count();
    for (size_t i = 0; i < n; ++i) {
        auto ch = ChannelAt((static_cast<size_t>(player_id) + i) % n);
        if (!ch)
            continue;
        gdb::HandleGameFrameReq req;
        gdb::HandleGameFrameRsp rsp;
        brpc::Controller cntl;
        req.set_player_id(player_id);
        req.set_request_payload(request_payload);
        gdb::GameDbService_Stub stub(ch.get());
        stub.HandleGameFrame(&cntl, &req, &rsp, nullptr);
        if (cntl.Failed()) {
            if (err)
                *err = cntl.ErrorText();
            continue;
        }
        if (!rsp.ok()) {
            if (err)
                *err = rsp.message().empty() ? "handle_frame_failed" : rsp.message();
            if (!rsp.response_frame().empty())
                *response_frame = rsp.response_frame();
            return false;
        }
        *response_frame = rsp.response_frame();
        return true;
    }
    if (err && err->empty())
        *err = "gamedb unavailable";
    return false;
}

bool BrpcGameDbRepository::FriendOp(const gdb::FriendOpReq &req, gdb::FriendOpRsp *rsp,
                                    std::string *err) {
    if (!rsp)
        return false;
    rsp->Clear();
    const uint64_t pid = req.actor_player_id();
    const size_t n = channel_count();
    for (size_t i = 0; i < n; ++i) {
        const size_t idx = pid != 0 ? (static_cast<size_t>(pid) + i) % n : i;
        auto ch = ChannelAt(idx);
        if (!ch)
            continue;
        brpc::Controller cntl;
        gdb::FriendOpRsp local;
        gdb::GameDbService_Stub stub(ch.get());
        stub.FriendOp(&cntl, &req, &local, nullptr);
        if (cntl.Failed()) {
            if (err)
                *err = cntl.ErrorText();
            continue;
        }
        *rsp = local;
        if (err)
            *err = local.message();
        return local.ok() || !local.error_code().empty();
    }
    if (err && err->empty())
        *err = "gamedb unavailable";
    rsp->set_ok(false);
    rsp->set_error_code("ERR_DEPENDENCY_UNAVAILABLE");
    rsp->set_message("gamedb unavailable");
    return false;
}
