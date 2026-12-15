#pragma once

#include "GatewayRpcChannels.h"
#include "session.pb.h"

#include <brpc/channel.h>
#include <brpc/controller.h>

namespace gateway_rpc {

/** 同步发送一次，只判断传输结果。业务拒绝由各接口自行处理，禁止在这里重试。 */
template <typename Stub, typename Method, typename Request, typename Response>
bool CallOnce(brpc::Channel *channel, Method method, const Request &req, Response *rsp) {
    if (!channel || !rsp)
        return false;
    Stub stub(channel);
    brpc::Controller cntl;
    cntl.set_timeout_ms(GatewayRpcChannels::Instance().timeout_ms());
    (stub.*method)(&cntl, &req, rsp, nullptr);
    return !cntl.Failed();
}

/** 持有同一版快照直到同步调用结束，避免通道热更新使在途 Stub 悬空。 */
template <typename Method, typename Request, typename Response>
bool CallSessionOnce(Method method, const Request &req, Response *rsp) {
    auto snapshot = GatewayRpcChannels::Instance().CurrentSnapshot();
    return snapshot && CallOnce<sess::SessionService_Stub>(snapshot->session.get(), method, req, rsp);
}

}  // namespace gateway_rpc
