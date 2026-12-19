#include "GatewayRpcCall.h"
#include "GatewayLeaveRoute.h"
#include "GatewayLogicClient.h"

#include <cstdio>

namespace {
struct Probe {
    int calls = 0;
    int timeout_ms = 0;
    bool ok = false;
};

// 只记录同步调用，不连接真实服务。传输成功时故意保留业务拒绝。
struct FakeStub {
    explicit FakeStub(brpc::Channel *) {}

    void Invoke(brpc::Controller *cntl, const bool *fail, Probe *rsp, google::protobuf::Closure *) {
        ++rsp->calls;
        rsp->timeout_ms = cntl->timeout_ms();
        if (*fail)
            cntl->SetFailed("test transport failure");
    }
};
}  // namespace

int main() {
    SessionHandle bound;
    bound.map_instance_id = 1002;
    bound.owner_epoch = 3;
    bound.gamelogic_instance_id = "gl-1";
    bound.route_version = 7;
    auto leave_version = [&](uint64_t map, uint64_t epoch, const char *owner, uint64_t version) {
        SessionHandle resolved;
        resolved.map_instance_id = map;
        resolved.owner_epoch = epoch;
        resolved.gamelogic_instance_id = owner;
        resolved.route_version = version;
        gateway::PreserveLeaveRouteVersion(bound, resolved);
        return resolved.route_version;
    };
    if (leave_version(1002, 3, "gl-1", 2) != 7 ||
        leave_version(1002, 3, "gl-1", 8) != 8 ||
        leave_version(1003, 3, "gl-1", 2) != 2 ||
        leave_version(1002, 4, "gl-1", 2) != 2 ||
        leave_version(1002, 3, "gl-0", 2) != 2 ||
        leave_version(1002, 3, "", 2) != 2)
        return 10;

    brpc::Channel channel;
    Probe rsp;
    using gateway_rpc::CallOnce;
    if (CallOnce<FakeStub>(nullptr, &FakeStub::Invoke, false, &rsp) ||
        CallOnce<FakeStub>(&channel, &FakeStub::Invoke, false, static_cast<Probe *>(nullptr)) ||
        rsp.calls != 0)
        return 1;
    if (!CallOnce<FakeStub>(&channel, &FakeStub::Invoke, false, &rsp) || rsp.ok ||
        rsp.calls != 1 || rsp.timeout_ms != GatewayRpcChannels::Instance().timeout_ms())
        return 2;
    if (CallOnce<FakeStub>(&channel, &FakeStub::Invoke, true, &rsp) || rsp.calls != 2)
        return 3;
    sess::LogoutRequest req;
    sess::LogoutResponse out;
    if (gateway_rpc::CallSessionOnce(&sess::SessionService_Stub::LogoutV2, req, &out))
        return 4;
    glrpc::ClientCommand command;
    glrpc::CommandResult result;
    if (GatewayLogicClient::Instance().Dispatch("unknown-logic", command, &result))
        return 5;
    std::puts("gateway_rpc_call_test PASS");
    return 0;
}
