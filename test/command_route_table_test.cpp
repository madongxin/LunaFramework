#include "CommandContract.h"
#include "CommandPolicy.h"
#include "CommandSpec.h"
#include "MessageRoute.h"

#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>

namespace {

using namespace command_test;
using gameproto::CommandDecision;
using gameproto::CommandTrustLevel;
int failures = 0;

void Expect(bool ok, const std::string &what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what.c_str());
        ++failures;
    }
}

void CheckPolicy(Request::BodyCase body, const std::string &name, bool formal, bool preauth,
                 bool bound) {
    for (auto trust : {CommandTrustLevel::PreAuthClient, CommandTrustLevel::AuthenticatedClient}) {
        const bool login = trust == CommandTrustLevel::AuthenticatedClient;
        const bool allowed = login ? bound : preauth;
        std::string code;
        const auto decision = gameproto::ValidateCommandPolicy(body, trust, formal, &code);
        Expect(allowed ? decision == CommandDecision::Allow
                       : decision == CommandDecision::Forbid && code == "ERR_COMMAND_FORBIDDEN",
               name + (login ? " bound" : " preauth") + (formal ? " formal" : " dev"));
    }
}

void CheckCommand(const Contract &c, const google::protobuf::FieldDescriptor *field) {
    const auto &name = field->name();
    const auto *spec = gameproto::FindCommandSpec(c.body);
    Expect(spec && spec->body == c.body, name + " missing or wrong spec");
    if (!spec)
        return;

    const bool global = c.route != Route::Local;
    const bool mail = c.route == Route::Mailbox || c.route == Route::Delivery;
    const bool preauth = c.access == Access::PreAuth || c.access == Access::Both;
    const bool bound = c.access == Access::Bound || c.access == Access::Both;
    const bool debug = c.access == Access::Debug;
    Expect(spec->preauth_allow == preauth, name + " preauth_allow");
    Expect(spec->authenticated_allow == bound, name + " authenticated_allow");
    Expect(spec->dangerous == debug, name + " dangerous");
    Expect(spec->needs_session_token == (c.token != Token::None), name + " needs_session_token");

    Request req;
    req.GetReflection()->MutableMessage(&req, field);
    Expect(req.body_case() == c.body, name + " body");
    Expect(spec->mail == mail && gameproto::IsMailBoundRequest(req) == mail, name + " mail");
    Expect(spec->global_service == global && gameproto::IsGlobalServiceRequest(req) == global,
           name + " global");
    Expect(gameproto::IsLogicBoundRequest(req) == !global, name + " logic");
    CheckPolicy(c.body, name, true, preauth, bound);
    CheckPolicy(c.body, name, false, preauth, bound);
}

}  // namespace

int main() {
    const auto *body = Request::descriptor()->FindOneofByName("body");
    if (!body) {
        std::puts("FAIL: GameRequest.body missing");
        return 1;
    }
    // 进程内显式固定开发开关，避免继承启动环境导致调试命令偶发放行。
    ::unsetenv("LUNASERVER_FORMAL");
    ::unsetenv("LUNASERVER_ALLOW_UNSAFE_DEBUG_COMMANDS");
    int count = 0;
    const auto *table = gameproto::CommandSpecTable(&count);
    std::set<int> specs, contracts;
    for (int i = 0; i < count; ++i) {
        const int id = table[i].body;
        Expect(specs.insert(id).second, "duplicate spec " + std::to_string(id));
    }
    for (const auto &c : kCommands) {
        const auto *field = Request::descriptor()->FindFieldByNumber(c.body);
        if (!field || field->containing_oneof() != body ||
            field->cpp_type() != google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) {
            Expect(false, "invalid contract " + std::to_string(c.body));
            continue;
        }
        Expect(contracts.insert(c.body).second, field->name() + " duplicate contract");
        CheckCommand(c, field);
    }
    for (int i = 0; i < body->field_count(); ++i) {
        const auto *field = body->field(i);
        Expect(specs.erase(field->number()) == 1, field->name() + " missing spec");
        Expect(contracts.count(field->number()) == 1, field->name() + " missing contract");
    }
    for (int id : specs)
        Expect(false, "extra spec " + std::to_string(id));

    // 即使开发开关误开，正式模式也必须拒绝所有危险命令。
    ::setenv("LUNASERVER_ALLOW_UNSAFE_DEBUG_COMMANDS", "1", 1);
    for (const auto &c : kCommands) {
        if (c.access != Access::Debug)
            continue;
        const auto *field = Request::descriptor()->FindFieldByNumber(c.body);
        if (field) {
            CheckPolicy(c.body, field->name(), false, false, true);
            CheckPolicy(c.body, field->name(), true, false, false);
        }
    }
    for (auto invalid : {Request::BODY_NOT_SET, static_cast<Request::BodyCase>(9)}) {
        Expect(!gameproto::FindCommandSpec(invalid), "unexpected invalid spec");
        CheckPolicy(invalid, "empty/unknown", true, false, false);
        CheckPolicy(invalid, "empty/unknown", false, false, false);
    }
    std::printf("command_route_table_test cases=%d\n", body->field_count());
    if (failures)
        return 1;
    std::puts("command_route_table_test PASS");
    return 0;
}
