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
    "combat",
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
    "combat",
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
_LOWER = {"interfaces", "db", "redis", "tcp", "http", "base", "log", "timer", "generated"}
ALLOW = {
    "apps": set(ROOTS) | {"generated"},
    "game": {"runtime", "game"} | set(RUNTIME_PARTS) | _LOWER,
    "runtime": {"runtime"} | set(RUNTIME_PARTS) | _LOWER,
    "db": {"interfaces", "redis", "base", "log", "timer", "db", "generated"},
    "tcp": {"base", "log", "timer", "tcp"},
    "http": {"tcp", "base", "log", "timer", "http", "generated"},
    "redis": {"base", "log", "redis"},
    "base": {"log", "base"},
    "log": {"base", "log"},
    "timer": {"base", "log", "timer"},
    "interfaces": {"interfaces"},
}
for _part in RUNTIME_PARTS:
    ALLOW[_part] = {"runtime", _part} | set(RUNTIME_PARTS) | _LOWER
# (源模块, 目标模块, 头文件名)。只减不增：新的 basename 不算在内。
# tcp 已通过回调注入解耦 AoiStrip.h；base 已迁出 PrometheusMetrics 并禁止反向依赖 metrics/map。
GRANDFATHER = {
    ("base", "tcp", "EventLoop.h"),
    ("db", "game", "MailStore.h"),
    ("db", "game", "SessionStore.h"),
    ("db", "config", "FormalMode.h"),
    ("db", "config", "FriendEnvConfig.h"),
    ("db", "config", "GatewayConfigPath.h"),
    ("db", "config", "ProcessEnvConfig.h"),
    ("db", "metrics", "OpsMetrics.h"),
    ("db", "protocol", "PublicError.h"),
    ("db", "runtime", "BrpcSslUtil.h"),
    ("db", "runtime", "NatsThinClient.h"),
    ("db", "tcp", "EventLoop.h"),
    ("http", "auth", "HttpAdminAccess.h"),
    ("http", "config", "FormalMode.h"),
    ("http", "config", "ProcessEnvConfig.h"),
    ("log", "timer", "TimeStamp.h"),
    ("aoi", "game", "ProtoFraming.h"),
    ("map", "game", "GatewayPushClient.h"),
    ("map", "game", "PlacementStore.h"),
    ("map", "game", "SessionStore.h"),
    ("health", "game", "PlacementStore.h"),
    ("health", "game", "SessionStore.h"),
    ("health", "game", "GatewayRpcChannels.h"),
    ("runtime", "game", "GatewayConnRegistry.h"),
    ("runtime", "game", "PlacementStore.h"),
    ("runtime", "game", "ProtoFraming.h"),
    ("tcp", "config", "MoveSendConfig.h"),
    ("tcp", "config", "NetIoEnvConfig.h"),
    ("tcp", "transport", "ParkProbe.h"),
    ("tcp", "transport", "SendBufV2.h"),
    ("transport", "game", "CommandSpec.h"),
    ("transport", "game", "GameService.h"),
    ("transport", "game", "GatewayConnRegistry.h"),
    ("transport", "game", "ProtoFraming.h"),
    ("protocol", "game", "ProtoFraming.h"),
    ("outbox", "game", "GatewayConnRegistry.h"),
    ("timer", "tcp", "Channel.h"),
    ("timer", "tcp", "EventLoop.h"),
}
INC = re.compile(r'^\s*#\s*include\s*"([^"]+)"')


def module_of_rel(rel):
    parts = rel.split("/")
    if len(parts) >= 3 and parts[0] == "runtime" and parts[1] in RUNTIME_PARTS:
        return parts[1]
    if parts and parts[0] in ALLOW:
        return parts[0]
    return None


def build_index(root, game_headers):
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
                rel = os.path.relpath(os.path.join(dirpath, name), root).replace(os.sep, "/")
                owner = module_of_rel(rel)
                if owner:
                    index.setdefault(name, set()).add(owner)
                    if owner == "game":
                        game_headers.setdefault(name, set()).add(rel)
    return index


def dest_module(include, index):
    base = os.path.basename(include)
    # 生成的 protobuf 头在构建目录 generated/proto，不归到手写模块。
    if base.endswith(".pb.h"):
        return "generated"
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


def game_boundary(src, dst):
    # 共享头可放在 game 根目录。各服务的入口、内部实现和 Gateway TCP 细节留在所属模块。
    a, b = src.split("/"), dst.split("/")
    if len(b) < 3 or (len(a) >= 3 and a[1] == b[1]):
        return None
    if dst.startswith("game/gateway/tcp/"):
        return "Gateway TCP implementation"
    if len(b) >= 4 and b[2] in ("rpc", "brpc") and b[-1].endswith(
            ("Impl.h", "Internal.h", "Server.h", "Impl.hpp", "Internal.hpp", "Server.hpp")):
        return "private RPC implementation"
    if len(a) >= 3 and (a[1], b[1]) in {("session", "logic"), ("gamedb", "gateway")}:
        return "forbidden service dependency"
    return None


def check_game_include(src, include, game_headers, edges):
    # 先匹配相对路径或仓库路径，再解析仅写头文件名的常用形式。
    candidates = game_headers.get(os.path.basename(include), set())
    relative = os.path.normpath(os.path.join(os.path.dirname(src), include)).replace(os.sep, "/")
    if relative in candidates:
        dst = relative
    elif include in candidates:
        dst = include
    elif len(candidates) == 1:
        dst = next(iter(candidates))
    elif candidates:
        return "ambiguous game header %s (%s)" % (include, ", ".join(sorted(candidates)))
    else:
        return None
    a, b = src.split("/"), dst.split("/")
    if len(a) >= 3 and len(b) >= 3 and a[1] != b[1]:
        key = (a[1], b[1])
        edges[key] = edges.get(key, 0) + 1
    reason = game_boundary(src, dst)
    if reason:
        return "-> %s (%s)" % (dst, reason)
    return None


def banned(src, base):
    if src == "base" and base in ("MapInstanceRegistry.h", "MapLineView.h", "OpsMetrics.h"):
        return True
    # tcp 禁止直接包含任何 Aoi*.h（已由回调注入解耦）。
    if src == "tcp" and base.startswith("Aoi") and base.endswith(".h"):
        return True
    return False


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else "."
    game_headers = {}
    index = build_index(root, game_headers)
    game_edges = {}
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
                if not name.endswith((".h", ".hpp", ".cpp", ".cc")):
                    continue
                if name.endswith(".pb.h") or name.endswith(".pb.cc"):
                    continue
                path = os.path.join(dirpath, name)
                rel = os.path.relpath(path, root).replace(os.sep, "/")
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
                    if src == dst == "game":
                        issue = check_game_include(rel, include, game_headers, game_edges)
                        if issue:
                            violations.append("%s:%d %s" % (rel, lineno, issue))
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
    print("game_submodule_edges")
    for (src, dst), count in sorted(game_edges.items()):
        print("  game/%s -> game/%s %d" % (src, dst, count))
    print("grandfather_edges")
    for (src, dst) in sorted(grandfather_hits):
        print("  %s -> %s %d" % (src, dst, grandfather_hits[(src, dst)]))
    print("banned_headers")
    print("  tcp Aoi*.h 禁止（已通过回调注入解耦）")
    print("  base MapInstanceRegistry.h / MapLineView.h / OpsMetrics.h 禁止")
    print("unresolved_includes %d" % sum(unresolved.values()))
    print("new_disallowed_includes %d" % len(violations))
    for item in violations:
        print(item)
    return 1 if violations else 0


if __name__ == "__main__":
    sys.exit(main())
