#!/usr/bin/env python3
"""把 game/lua/session/kLua*.lua 嵌成头文件。嵌入字节与源文件相同。"""
import sys
from pathlib import Path

def main():
    if len(sys.argv) not in (3, 4):
        sys.stderr.write("usage: embed_session_lua.py SRC_DIR OUT_H [MACRO]\n")
        return 2
    src = Path(sys.argv[1])
    out = Path(sys.argv[2])
    macro = sys.argv[3] if len(sys.argv) == 4 else "SESSION_LUA_EMBED_LIST"
    files = sorted(src.glob("*.lua"))
    if not files:
        sys.stderr.write("no lua files in %s\n" % src)
        return 1
    parts = [
        "#pragma once\n",
        "/* 由 scripts/embed_session_lua.py 生成。不要手改。 */\n",
    ]
    macros = []
    for path in files:
        body = path.read_bytes()
        if b")LUAEMBED" in body:
            sys.stderr.write("delimiter collides: %s\n" % path.name)
            return 1
        name = path.stem
        parts.append("constexpr char %s[] = R\"LUAEMBED(%s)LUAEMBED\";\n" % (name, body.decode()))
        macros.append('X(%s, "%s")' % (name, path.name))
    parts.append("#define %s \\\n" % macro)
    parts.append(" \\\n".join(macros))
    parts.append("\n")
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text("".join(parts))
    return 0

if __name__ == "__main__":
    sys.exit(main())
