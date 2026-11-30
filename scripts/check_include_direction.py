#!/usr/bin/env python3
# 提示反向 include。退出码始终是 0，不作为 CI 必过项。
import os
import re
import sys

ROOTS = ["apps", "base", "db", "game", "http", "log", "redis", "runtime", "tcp", "timer"]
# 允许的依赖方向：左边可以 include 右边。
ALLOW = {
    "apps": set(ROOTS),
    "runtime": {"base", "db", "game", "log", "redis", "runtime", "tcp", "timer"},
    "game": {"base", "db", "game", "log", "redis", "timer"},
    "db": {"base", "db", "log", "redis", "timer"},
    "tcp": {"base", "log", "tcp", "timer"},
    "http": {"base", "log", "http", "tcp", "timer"},
    "redis": {"base", "log", "redis"},
    "base": {"base", "log"},
    "log": {"base", "log"},
    "timer": {"base", "log", "timer"},
}
INC = re.compile(r'^\s*#include\s+"([^"]+)"')


def module_of(path):
    parts = path.split("/")
    if parts and parts[0] in ALLOW:
        return parts[0]
    return None


def target_module(include, src_mod):
    if include.startswith("../"):
        return None
    first = include.split("/")[0]
    if first in ALLOW:
        return first
    # "Foo.h" in the same directory is not a cross-module include.
    return src_mod


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else "."
    hits = []
    for mod in ROOTS:
        base = os.path.join(root, mod)
        if not os.path.isdir(base):
            continue
        for dirpath, _, files in os.walk(base):
            for name in files:
                if not name.endswith((".h", ".cpp", ".cc")):
                    continue
                if name.endswith(".pb.h") or name.endswith(".pb.cc"):
                    continue
                path = os.path.join(dirpath, name)
                rel = os.path.relpath(path, root)
                src = module_of(rel)
                try:
                    lines = open(path, encoding="utf-8", errors="replace")
                except OSError:
                    continue
                for i, line in enumerate(lines, 1):
                    m = INC.match(line)
                    if not m:
                        continue
                    dst = target_module(m.group(1), src)
                    if dst is None or dst == src:
                        continue
                    if dst not in ALLOW.get(src, set()):
                        hits.append("%s:%d %s -> %s (%s)" % (rel, i, src, dst, m.group(1)))
    print("reverse_or_unexpected_includes %d" % len(hits))
    for h in hits:
        print(h)
    return 0


if __name__ == "__main__":
    sys.exit(main())
