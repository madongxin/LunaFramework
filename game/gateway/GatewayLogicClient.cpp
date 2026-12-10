/**
 * @file GatewayLogicClient.cpp
 * @brief GatewayLogicClient 实现：按 logic_instance_id 精确路由的 GameLogicService RPC 封装。
 */
#include "GatewayLogicClient.h"

#include "GatewayAuthClients.h"
#include "Logging.h"

#include <brpc/channel.h>

#include <memory>
#include <unistd.h>

GatewayLogicClient &GatewayLogicClient::Instance() {
    static GatewayLogicClient g;
    return g;
}

/**
 * 同步绑定玩家到指定 GameLogic 实例。
 * - 若 RPC 正常返回但 `rsp->ok()` 为 false（业务拒绝，如 fence 过期），立即返回 false 不重试；
 * - 若 RPC 传输失败（如节点短时抖动/建连中），最多尝试 4 次，每次退避 250ms。
 */
bool GatewayLogicClient::BindPlayer(const std::string &logic_instance_id,
                                    const glrpc::BindPlayerRequest &req,
                                    glrpc::BindPlayerResponse *rsp) {
    auto ch = GatewayAuthClients::Instance().SharedLogicChannel(logic_instance_id);
    if (!ch || !rsp)
        return false;
    const int timeout_ms = GatewayAuthClients::Instance().timeout_ms();
    for (int attempt = 0; attempt < 4; ++attempt) {
        glrpc::GameLogicService_Stub stub(ch.get());
        brpc::Controller cntl;
        cntl.set_timeout_ms(timeout_ms);
        rsp->Clear();
        stub.BindPlayer(&cntl, &req, rsp, nullptr);
        if (!cntl.Failed() && rsp->ok())
            return true;
        if (!cntl.Failed())
            return false;  // 业务层明确拒绝，无需重试
        LOG_WARN << "BindPlayer rpc failed logic=" << logic_instance_id << " attempt=" << attempt
                 << " err=" << cntl.ErrorText();
        if (attempt == 3)
            break;
        ::usleep(250000);
    }
    return false;
}

/** 同步解绑目标 GameLogic 上的玩家。 */
bool GatewayLogicClient::UnbindPlayer(const std::string &logic_instance_id,
                                      const glrpc::UnbindPlayerRequest &req,
                                      glrpc::UnbindPlayerResponse *rsp) {
    auto ch = GatewayAuthClients::Instance().SharedLogicChannel(logic_instance_id);
    if (!ch || !rsp)
        return false;
    glrpc::GameLogicService_Stub stub(ch.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.UnbindPlayer(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/**
 * 异步解绑目标 GameLogic 上的玩家（fire-and-forget，不阻塞调用方）。
 * - 堆上分配 `UnbindCtx` 并持有一份 `channel_keep`，确保即使快照热更新旧 Channel 也能活到回调结束；
 * - 回调内使用 `unique_ptr` 接管释放 `UnbindCtx`，失败仅记录告警日志。
 */
void GatewayLogicClient::UnbindPlayerAsync(const std::string &logic_instance_id,
                                           const glrpc::UnbindPlayerRequest &req) {
    auto ch = GatewayAuthClients::Instance().SharedLogicChannel(logic_instance_id);
    if (!ch)
        return;
    struct UnbindCtx {
        brpc::Controller cntl;
        glrpc::UnbindPlayerRequest req;
        glrpc::UnbindPlayerResponse rsp;
        std::shared_ptr<brpc::Channel> channel_keep;
        std::string logic_id;
        uint64_t player_id = 0;
    };
    // bRPC 在回调结束时 delete 这个 ctx，不能交给 unique_ptr。
    auto *ctx = new UnbindCtx();
    ctx->channel_keep = ch;
    ctx->logic_id = logic_instance_id;
    ctx->player_id = req.player_id();
    ctx->req = req;
    ctx->cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    glrpc::GameLogicService_Stub stub(ch.get());
    stub.UnbindPlayer(&ctx->cntl, &ctx->req, &ctx->rsp,
                      brpc::NewCallback(
                          +[](UnbindCtx *c) {
                              std::unique_ptr<UnbindCtx> guard(c);
                              if (c->cntl.Failed() || !c->rsp.ok()) {
                                  LOG_WARN << "UnbindPlayerAsync failed player=" << c->player_id
                                           << " logic=" << c->logic_id << " err="
                                           << (c->cntl.Failed() ? c->cntl.ErrorText()
                                                                : c->rsp.message());
                              }
                          },
                          ctx));
}

/** 冻结源 GameLogic 上的玩家（跨服迁移前暂停其状态变更；同时校验 `rsp->ok()`）。 */
bool GatewayLogicClient::FreezePlayer(const std::string &logic_instance_id,
                                      const glrpc::FreezePlayerRequest &req,
                                      glrpc::FreezePlayerResponse *rsp) {
    auto ch = GatewayAuthClients::Instance().SharedLogicChannel(logic_instance_id);
    if (!ch || !rsp)
        return false;
    glrpc::GameLogicService_Stub stub(ch.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.FreezePlayer(&cntl, &req, rsp, nullptr);
    return !cntl.Failed() && rsp->ok();
}

/** 从源 GameLogic 导出玩家运行时快照（同时校验 `rsp->ok()`）。 */
bool GatewayLogicClient::ExportPlayerSnapshot(const std::string &logic_instance_id,
                                              const glrpc::ExportPlayerSnapshotRequest &req,
                                              glrpc::ExportPlayerSnapshotResponse *rsp) {
    auto ch = GatewayAuthClients::Instance().SharedLogicChannel(logic_instance_id);
    if (!ch || !rsp)
        return false;
    glrpc::GameLogicService_Stub stub(ch.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.ExportPlayerSnapshot(&cntl, &req, rsp, nullptr);
    return !cntl.Failed() && rsp->ok();
}

/** 向目标 GameLogic 导入玩家运行时快照（同时校验 `rsp->ok()`）。 */
bool GatewayLogicClient::ImportPlayerSnapshot(const std::string &logic_instance_id,
                                              const glrpc::ImportPlayerSnapshotRequest &req,
                                              glrpc::ImportPlayerSnapshotResponse *rsp) {
    auto ch = GatewayAuthClients::Instance().SharedLogicChannel(logic_instance_id);
    if (!ch || !rsp)
        return false;
    glrpc::GameLogicService_Stub stub(ch.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.ImportPlayerSnapshot(&cntl, &req, rsp, nullptr);
    return !cntl.Failed() && rsp->ok();
}

/** 向指定 GameLogic 分发已鉴权玩家的正式业务指令。 */
bool GatewayLogicClient::Dispatch(const std::string &logic_instance_id,
                                  const glrpc::ClientCommand &req, glrpc::CommandResult *rsp) {
    auto ch = GatewayAuthClients::Instance().SharedLogicChannel(logic_instance_id);
    if (!ch || !rsp)
        return false;
    glrpc::GameLogicService_Stub stub(ch.get());
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayAuthClients::Instance().timeout_ms());
    stub.Dispatch(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}
