/**
 * @file GatewayPushClient.cpp
 * @brief GatewayPushClient 实现：基于 RCU 不可变快照的按 gateway_instance_id 定向 bRPC 推送与踢人。
 */
#include "GatewayPushClient.h"

#include "IServiceRegistry.h"
#include "Logging.h"

#include <brpc/callback.h>
#include <brpc/channel.h>

#include <atomic>
#include <memory>
#include <vector>

GatewayPushClient &GatewayPushClient::Instance() {
    static GatewayPushClient g;
    return g;
}

/** acquire 语义无锁读取当前快照，调用方持有期间旧快照里的 Channel 不会被释放。 */
std::shared_ptr<const GatewayPushSnapshot> GatewayPushClient::Current() const {
    return std::atomic_load_explicit(&snap_, std::memory_order_acquire);
}

/** 递增版本号并 release 语义整份替换快照，避免读路径加锁。 */
void GatewayPushClient::Publish(std::shared_ptr<GatewayPushSnapshot> next) {
    if (!next)
        return;
    next->version = version_.fetch_add(1, std::memory_order_relaxed) + 1;
    std::atomic_store_explicit(&snap_, std::shared_ptr<const GatewayPushSnapshot>(std::move(next)),
                               std::memory_order_release);
}

uint64_t GatewayPushClient::snapshot_version() const {
    auto s = Current();
    return s ? s->version : 0;
}

/**
 * 为指定 `gateway_instance_id` 建立或更新 bRPC Channel，并拷贝旧快照发布新版。
 * - 拒绝 `0.0.0.0:` 作为可路由的通告端点；
 * - 若 ID 与地址与当前快照完全一致则直接返回，避免无谓重建连接；
 * - `max_retry = 0` 禁止框架层隐式重发；Init 失败保留旧快照。
 */
void GatewayPushClient::SetGatewayPushAddr(const std::string &gateway_instance_id,
                                           const std::string &addr) {
    if (gateway_instance_id.empty() || addr.empty())
        return;
    // 拒绝把 listen 通配地址当 push 端点
    if (addr.rfind("0.0.0.0:", 0) == 0) {
        LOG_WARN << "GatewayPushClient refuse 0.0.0.0 advertise for " << gateway_instance_id;
        return;
    }

    auto prev = Current();
    if (prev) {
        auto ait = prev->addrs.find(gateway_instance_id);
        auto cit = prev->by_gateway_id.find(gateway_instance_id);
        if (ait != prev->addrs.end() && ait->second == addr && cit != prev->by_gateway_id.end() &&
            cit->second) {
            return;  // 无变化
        }
    }

    auto ch = std::make_shared<brpc::Channel>();
    brpc::ChannelOptions opt;
    opt.timeout_ms = 2000;
    opt.max_retry = 0;
    if (ch->Init(addr.c_str(), &opt) != 0) {
        LOG_ERROR << "GatewayPushClient Init failed " << addr << " (keep last snapshot)";
        return;
    }

    auto next = std::make_shared<GatewayPushSnapshot>();
    if (prev) {
        next->by_gateway_id = prev->by_gateway_id;
        next->addrs = prev->addrs;
    }
    next->by_gateway_id[gateway_instance_id] = std::move(ch);
    next->addrs[gateway_instance_id] = addr;
    Publish(std::move(next));
    LOG_INFO << "GatewayPushClient mapped " << gateway_instance_id << " -> " << addr;
}

/**
 * 解析并缓存目标 Gateway 的 Push Channel：
 * 先查当前内存快照，未命中再通过 `ServiceRegistryFacade` 查询 `gateway_push` 服务实例列表并建链。
 */
bool GatewayPushClient::EnsureChannel(const std::string &gateway_instance_id) {
    {
        auto s = Current();
        if (s && s->by_gateway_id.count(gateway_instance_id))
            return true;
    }
    std::vector<IServiceRegistry::ServiceInstance> insts;
    if (!ServiceRegistryFacade::Get().Active().Discover("gateway_push", &insts))
        return false;
    for (const auto &inst : insts) {
        if (inst.instance_id == gateway_instance_id && !inst.address.empty()) {
            SetGatewayPushAddr(gateway_instance_id, inst.address);
            break;
        }
    }
    auto s = Current();
    return s && s->by_gateway_id.count(gateway_instance_id) > 0;
}

/**
 * 同步调用目标 Gateway 的 `GatewayPushService.PushBatch`。
 * 在途期间额外拷贝持有 `shared_ptr<brpc::Channel>`，确保快照更新不会销毁正在使用的 Channel。
 */
bool GatewayPushClient::PushBatch(const std::string &gateway_instance_id,
                                  const gwpush::PushBatchRequest &req,
                                  gwpush::PushBatchResponse *rsp) {
    if (!rsp)
        return false;
    if (!EnsureChannel(gateway_instance_id)) {
        rsp->set_ok(false);
        rsp->set_message("gateway push addr unknown (no discovery/static mapping)");
        return false;
    }
    auto s = Current();
    if (!s) {
        rsp->set_ok(false);
        rsp->set_message("gateway push snapshot missing");
        return false;
    }
    auto it = s->by_gateway_id.find(gateway_instance_id);
    if (it == s->by_gateway_id.end() || !it->second) {
        rsp->set_ok(false);
        rsp->set_message("gateway push channel missing");
        return false;
    }
    auto ch = it->second;  // 持有在途，防止快照替换释放 Channel
    gwpush::GatewayPushService_Stub stub(ch.get());
    brpc::Controller cntl;
    stub.PushBatch(&cntl, &req, rsp, nullptr);
    if (cntl.Failed()) {
        rsp->set_ok(false);
        rsp->set_message(cntl.ErrorText());
        return false;
    }
    return rsp->ok();
}

/**
 * 异步调用目标 Gateway 的 `GatewayPushService.KickConnection`（用于顶号踢旧连接）。
 * - 堆上构造 `KickCtx` 并持有 `shared_ptr<brpc::Channel>` 保活；
 * - 回调通过 `std::unique_ptr<KickCtx>` 接管释放，仅在失败时记录告警，不阻塞调用线程。
 */
void GatewayPushClient::KickConnectionAsync(const std::string &gateway_instance_id,
                                            uint64_t player_id, const std::string &session_id,
                                            uint64_t generation, const std::string &reason) {
    if (gateway_instance_id.empty() || player_id == 0)
        return;
    if (!EnsureChannel(gateway_instance_id)) {
        LOG_WARN << "KickConnectionAsync no channel gw=" << gateway_instance_id
                 << " player=" << player_id;
        return;
    }
    auto s = Current();
    if (!s)
        return;
    auto it = s->by_gateway_id.find(gateway_instance_id);
    if (it == s->by_gateway_id.end() || !it->second)
        return;
    struct KickCtx {
        brpc::Controller cntl;
        gwpush::KickConnectionRequest req;
        gwpush::KickConnectionResponse rsp;
        std::shared_ptr<brpc::Channel> ch;
        std::string gw;
        uint64_t player_id = 0;
    };
    // bRPC 在回调结束时 delete 这个 ctx，不能交给 unique_ptr。
    auto *ctx = new KickCtx();
    ctx->ch = it->second;
    ctx->gw = gateway_instance_id;
    ctx->player_id = player_id;
    ctx->req.set_player_id(player_id);
    ctx->req.set_session_id(session_id);
    ctx->req.set_generation(generation);
    ctx->req.set_reason(reason);
    gwpush::GatewayPushService_Stub stub(ctx->ch.get());
    stub.KickConnection(&ctx->cntl, &ctx->req, &ctx->rsp,
                        brpc::NewCallback(
                            +[](KickCtx *c) {
                                std::unique_ptr<KickCtx> guard(c);
                                if (c->cntl.Failed() || !c->rsp.ok()) {
                                    LOG_WARN << "KickConnectionAsync failed gw=" << c->gw
                                             << " player=" << c->player_id << " err="
                                             << (c->cntl.Failed() ? c->cntl.ErrorText()
                                                                  : c->rsp.message());
                                }
                            },
                            ctx));
}
