#!/usr/bin/env python3
# 按文件名解析 #include "..."，对照目标方向。
# 目标图里允许的边通过。图外、但名单里已经有的头文件只报告。
# 名单外的新反向边，以及被禁头文件，退出码为 1。
import os
import re
import sys

ROOTS = [
    "apps",
    "aoi",
    "auth",
    "base",
    "config",
    "db",
    "game",
    "health",
    "http",
    "interfaces",
    "log",
    "map",
    "metrics",
    "outbox",
    "protocol",
    "redis",
    "runtime",
    "tcp",
    "timer",
    "transport",
]
# 这些名字在 runtime/ 下面，按子目录识别，不再并进 runtime。
RUNTIME_PARTS = {
    "aoi",
    "auth",
    "config",
    "health",
    "map",
    "metrics",
    "outbox",
    "protocol",
    "transport",
}
# 左边可以 include 右边。同一模块内的引用不记。
# 运行时子目录可以互相引用，也可以引用 runtime 根和底层模块，不能新增对 game 的依赖。
_LOWER = {"interfaces", "db", "redis", "tcp", "http", "base", "log", "timer"}
ALLOW = {
    "apps": set(ROOTS),
    "game": {"runtime", "game"} | set(RUNTIME_PARTS) | _LOWER,
    "runtime": {"runtime"} | set(RUNTIME_PARTS) | _LOWER,
    "db": {"interfaces", "redis", "base", "log", "timer", "db"},
    "tcp": {"base", "log", "timer", "tcp"},
    "http": {"tcp", "base", "log", "timer", "http"},
    "redis": {"base", "log", "redis"},
    "base": {"log", "base"},
    "log": {"base", "log"},
    "timer": {"base", "log", "timer"},
    "interfaces": {"interfaces"},
}
for _part in RUNTIME_PARTS:
    ALLOW[_part] = {"runtime", _part} | set(RUNTIME_PARTS) | _LOWER
# (源模块, 目标模块, 头文件名)。只减不增：新的 basename 不算在内。
# tcp 的 AoiStrip.h 仍在发送路径里，需先确认，本阶段不改。
# tcp 的 HttpContext.h 是尚未执行的解耦，本阶段不拆。
# base 不再包含 MapInstanceRegistry.h / MapLineView.h。这两份在 banned() 里直接失败。
GRANDFATHER = {
    ("base", "metrics", "OpsMetrics.h"),
    ("base", "tcp", "EventLoop.h"),
    ("db", "game", "GatewayConfigPath.h"),
    ("db", "game", "MailStore.h"),
    ("db", "game", "MailTypes.h"),
    ("db", "game", "SessionStore.h"),
    ("db", "game", "game.pb.h"),
    ("db", "config", "FormalMode.h"),
    ("db", "config", "FriendEnvConfig.h"),
    ("db", "config", "ProcessEnvConfig.h"),
    ("db", "metrics", "OpsMetrics.h"),
    ("db", "protocol", "PublicError.h"),
    ("db", "runtime", "BrpcSslUtil.h"),
    ("db", "runtime", "NatsThinClient.h"),
    ("db", "runtime", "gamedb.pb.h"),
    ("db", "tcp", "EventLoop.h"),
    ("http", "auth", "HttpAdminAccess.h"),
    ("http", "config", "FormalMode.h"),
    ("http", "config", "ProcessEnvConfig.h"),
    ("log", "timer", "TimeStamp.h"),
    ("runtime", "game", "GatewayConfigPath.h"),
    ("runtime", "game", "GatewayPushClient.h"),
    ("aoi", "game", "ProtoFraming.h"),
    ("aoi", "game", "game.pb.h"),
    ("map", "game", "GatewayPushClient.h"),
    ("map", "game", "PlacementStore.h"),
    ("map", "game", "SessionStore.h"),
    ("map", "game", "game.pb.h"),
    ("health", "game", "PlacementStore.h"),
    ("health", "game", "SessionStore.h"),
    ("health", "game", "GatewayAuthClients.h"),
    ("tcp", "aoi", "AoiStrip.h"),
    ("runtime", "game", "CommandSpec.h"),
    ("runtime", "game", "GameLogic.h"),
    ("runtime", "game", "GameService.h"),
    ("runtime", "game", "GatewayAuthPolicy.h"),
    ("runtime", "game", "GatewayConnRegistry.h"),
    ("runtime", "game", "GatewayLoginRoute.h"),
    ("runtime", "game", "MailService.h"),
    ("runtime", "game", "PlacementStore.h"),
    ("runtime", "game", "ProtoFraming.h"),
    ("runtime", "game", "PushReplayStore.h"),
    ("runtime", "game", "SessionStore.h"),
    ("runtime", "game", "game.pb.h"),
    ("tcp", "config", "MoveSendConfig.h"),
    ("tcp", "config", "NetIoEnvConfig.h"),
    ("tcp", "http", "HttpContext.h"),
    ("tcp", "transport", "ParkProbe.h"),
    ("tcp", "transport", "SendBufV2.h"),
    ("transport", "game", "CommandSpec.h"),
    ("transport", "game", "GameService.h"),
    ("transport", "game", "GatewayConnRegistry.h"),
    ("transport", "game", "ProtoFraming.h"),
    ("transport", "game", "game.pb.h"),
    ("protocol", "game", "ProtoFraming.h"),
    ("protocol", "game", "game.pb.h"),
    ("outbox", "game", "GatewayConnRegistry.h"),
    ("timer", "tcp", "Channel.h"),
    ("timer", "tcp", "EventLoop.h"),
}
INC = re.compile(r'^\s*#include\s+"([^"]+)"')


def module_of_rel(rel):
    parts = rel.split("/")
    if len(parts) >= 3 and parts[0] == "runtime" and parts[1] in RUNTIME_PARTS:
        return parts[1]
    if parts and parts[0] in ALLOW:
        return parts[0]
    return None


def build_index(root):
    # basename -> 所在模块。头文件进入索引，供被 include 时归类。
    # aoi/map/health 在 runtime/ 子目录里，不作为顶层目录去 walk。
    index = {}
    scan_roots = [m for m in ROOTS if m not in RUNTIME_PARTS]
    for mod in scan_roots:
        base = os.path.join(root, mod)
        if not os.path.isdir(base):
            continue
        for dirpath, _, files in os.walk(base):
            for name in files:
                if not name.endswith((".h", ".hpp")):
                    continue
                rel = os.path.relpath(os.path.join(dirpath, name), root)
                owner = module_of_rel(rel)
                if owner:
                    index.setdefault(name, set()).add(owner)
    return index


def dest_module(include, index):
    base = os.path.basename(include)
    mods = set(index.get(base, ()))
    first = include.split("/")[0]
    if "/" in include and first in ALLOW and not include.startswith(".."):
        return first
    # 编译搜索顺序：runtime/discovery、interfaces、runtime 及其子目录。
    # 相对路径写明 interfaces/ 的，记到契约目录。
    norm = include.replace("\\", "/")
    if "/interfaces/" in norm or norm.startswith("interfaces/"):
        return "interfaces"
    # IServiceRegistry.h 先命中 discovery，因为 StaticServiceRegistry 还写在那里。
    if base == "IServiceRegistry.h" and "runtime" in mods:
        return "runtime"
    # 其余同名头文件先命中 interfaces/。
    if "interfaces" in mods:
        return "interfaces"
    if "runtime" in mods and "interfaces" in mods:
        mods.discard("interfaces")
    if len(mods) == 1:
        return next(iter(mods))
    return None


def banned(src, base):
    if src == "base" and base in ("MapInstanceRegistry.h", "MapLineView.h"):
        return True
    # AoiStrip.h 在祖父名单里，是 tcp 唯一可以碰到的 Aoi 头。
    if src == "tcp" and base.startswith("Aoi") and base.endswith(".h") and base != "AoiStrip.h":
        return True
    return False


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else "."
    index = build_index(root)
    edges = {}
    grandfather_hits = {}
    violations = []
    unresolved = {}
    scan_roots = [m for m in ROOTS if m not in RUNTIME_PARTS]
    for mod in scan_roots:
        base_dir = os.path.join(root, mod)
        if not os.path.isdir(base_dir):
            continue
        for dirpath, _, files in os.walk(base_dir):
            for name in files:
                if not name.endswith((".h", ".cpp", ".cc")):
                    continue
                if name.endswith(".pb.h") or name.endswith(".pb.cc"):
                    continue
                path = os.path.join(dirpath, name)
                rel = os.path.relpath(path, root)
                src = module_of_rel(rel)
                if src is None:
                    continue
                try:
                    lines = open(path, encoding="utf-8", errors="replace")
                except OSError:
                    continue
                for lineno, line in enumerate(lines, 1):
                    matched = INC.match(line)
                    if not matched:
                        continue
                    include = matched.group(1)
                    dst = dest_module(include, index)
                    base = os.path.basename(include)
                    if dst is None:
                        unresolved[include] = unresolved.get(include, 0) + 1
                        continue
                    if dst == src:
                        continue
                    key = (src, dst)
                    edges[key] = edges.get(key, 0) + 1
                    allowed = dst in ALLOW.get(src, set())
                    grandfathered = (src, dst, base) in GRANDFATHER
                    if banned(src, base) or (not allowed and not grandfathered):
                        violations.append(
                            "%s:%d %s -> %s (%s)" % (rel, lineno, src, dst, base)
                        )
                    elif not allowed:
                        grandfather_hits[key] = grandfather_hits.get(key, 0) + 1

    print("include_edges")
    for (src, dst) in sorted(edges):
        kind = "allow" if dst in ALLOW.get(src, set()) else "grandfather"
        print("  %s %s -> %s %d" % (kind, src, dst, edges[(src, dst)]))
    print("grandfather_edges")
    for (src, dst) in sorted(grandfather_hits):
        print("  %s -> %s %d" % (src, dst, grandfather_hits[(src, dst)]))
    print("grandfather_headers")
    print("  tcp AoiStrip.h 需先确认，发送路径未改")
    print("  tcp HttpContext.h 解耦未做")
    print("  base MapInstanceRegistry.h 禁止")
    print("  base MapLineView.h 禁止")
    print("unresolved_includes %d" % sum(unresolved.values()))
    print("new_disallowed_includes %d" % len(violations))
    for item in violations:
        print(item)
    return 1 if violations else 0


if __name__ == "__main__":
    sys.exit(main())
