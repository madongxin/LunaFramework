/**
 * @brief 角色判断与重构前的字符串条件一致。
 */

#include "bootstrap/Role.h"

#include <cstdio>
#include <string>

namespace {

int g_fails = 0;

void Expect(bool cond, const char *msg) {
    if (cond) {
        std::printf("ok: %s\n", msg);
        return;
    }
    std::printf("FAIL: %s\n", msg);
    ++g_fails;
}

bool OldBackend(const std::string &role) {
    return role == "gamelogic" || role == "globalservice" || role == "session" || role == "gamedb";
}

bool OldGameTcp(const std::string &role) { return role == "all" || role == "gateway"; }

bool OldBrpc(const std::string &role) {
    return role == "gateway" || role == "gamelogic" || role == "globalservice" || role == "session" ||
           role == "gamedb";
}

bool OldSweep(const std::string &role) { return role == "session" || role == "all"; }

}  // namespace

int main() {
    const char *roles[] = {"gateway", "gamelogic", "session", "gamedb", "globalservice", "all", "nope"};
    for (const char *role : roles) {
        const std::string s(role);
        Expect(HasGameTcp(s) == OldGameTcp(s), "HasGameTcp");
        Expect(HasBrpcServer(s) == OldBrpc(s), "HasBrpcServer");
        Expect(IsBackendRole(s) == OldBackend(s), "IsBackendRole");
        Expect(RunsSessionSweep(s) == OldSweep(s), "RunsSessionSweep");
        Expect(RoleName(ParseRole(s)) == (ParseRole(s) == Role::Unknown ? std::string("未知")
                                                                        : s),
               "RoleName");
    }
    Expect(ParseRole("nope") == Role::Unknown, "unknown role");
    Expect(std::string(RoleName(Role::Unknown)) == "未知", "unknown name");
    Expect(!HasGameTcp("") && !IsBackendRole("gateway") && HasBrpcServer("gateway"), "edges");
    if (g_fails) {
        std::printf("%d failures\n", g_fails);
        return 1;
    }
    std::printf("PASS role_predicate_test\n");
    return 0;
}
