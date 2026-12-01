/**
 * 嵌入的会话脚本必须和 game/lua/session 里的源文件逐字节相同。
 */
#include "SessionStoreLua.h"
#include "PlacementStoreLua.h"
#include "PushReplayLuaEmbed.h"
#include "GatewayIdentityLuaEmbed.h"
#include "AuthTokenLuaEmbed.h"
#include "SessionFnLuaEmbed.h"
#include "SessionSweepLuaEmbed.h"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

namespace {

bool ReadFile(const std::string &path, std::string *out) {
    std::ifstream in(path.c_str(), std::ios::binary);
    if (!in)
        return false;
    out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return static_cast<bool>(in) || in.eof();
}

int g_fails = 0;

void Check(const char *dir, const char *file, const char *embedded) {
    const std::string path = std::string("game/lua/") + dir + "/" + file;
    std::string body;
    if (!ReadFile(path, &body)) {
        std::printf("FAIL read %s\n", path.c_str());
        ++g_fails;
        return;
    }
    if (body != embedded) {
        std::printf("FAIL bytes %s file=%zu embed=%zu\n", file, body.size(),
                    std::char_traits<char>::length(embedded));
        ++g_fails;
    }
}

}  // namespace

int main() {
#define X(sym, file) Check("session", file, session_store_lua::sym);
    SESSION_LUA_EMBED_LIST
#undef X
#define X(sym, file) Check("placement", file, placement_store_lua::sym);
    PLACEMENT_LUA_EMBED_LIST
#undef X
#define X(sym, file) Check("push", file, sym);
    PUSH_LUA_EMBED_LIST
#undef X
#define X(sym, file) Check("gateway", file, sym);
    GATEWAY_LUA_EMBED_LIST
#undef X
#define X(sym, file) Check("auth", file, sym);
    AUTH_LUA_EMBED_LIST
#undef X
#define X(sym, file) Check("session_fn", file, sym);
    SESSION_FN_LUA_EMBED_LIST
#undef X
#define X(sym, file) Check("session_sweep", file, sym);
    SESSION_SWEEP_LUA_EMBED_LIST
#undef X
    if (g_fails != 0)
        return 1;
    std::printf("OK session_lua_embed\n");
    return 0;
}
