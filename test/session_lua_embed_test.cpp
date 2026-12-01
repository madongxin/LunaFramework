/**
 * 嵌入的会话脚本必须和 game/lua/session 里的源文件逐字节相同。
 */
#include "SessionStoreLua.h"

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

void Check(const char *file, const char *embedded) {
    const std::string path = std::string("game/lua/session/") + file;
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
#define X(sym, file) Check(file, session_store_lua::sym);
    SESSION_LUA_EMBED_LIST
#undef X
    if (g_fails != 0)
        return 1;
    std::printf("OK session_lua_embed\n");
    return 0;
}
