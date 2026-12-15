#!/usr/bin/env bash
# 只读检查当前源码、CMake 配置和本地可执行文件。不启动服务，也不推断线上版本。
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
BUILD_DIR="${LUNASERVER_BUILD_DIR:-${MMO_BUILD_DIR:-$ROOT/build}}"

# Git HEAD 与配置阶段记录的 SHA 可能不同，尤其是先验证再提交时。
head_sha="$(git rev-parse --verify HEAD 2>/dev/null || echo unknown)"
header="$BUILD_DIR/generated/build_info_gen.h"
configured_sha=""
if [[ -r "$header" ]]; then
  configured_sha="$(sed -n 's/^#define LUNASERVER_GIT_SHA "\([0-9a-f]*\)"$/\1/p' "$header")"
fi
if [[ ! "$configured_sha" =~ ^([0-9a-f]{40}|[0-9a-f]{64})$ ]]; then
  configured_sha=unknown
fi

revision=unknown
tracked=unknown
if [[ "$head_sha" != unknown ]]; then
  if git diff --quiet HEAD --; then
    tracked=clean
  elif [[ $? == 1 ]]; then
    tracked=modified
  fi
  if [[ "$configured_sha" != unknown ]]; then
    revision=different
    if [[ "$configured_sha" == "$head_sha" ]]; then
      revision=match
    fi
  fi
fi

cache_value() {
  local key="$1" value=""
  if [[ -r "$BUILD_DIR/CMakeCache.txt" ]]; then
    value="$(sed -n "s/^${key}:[^=]*=//p" "$BUILD_DIR/CMakeCache.txt")"
  fi
  echo "${value:-unknown}"
}

echo "LunaServer version"
echo "  git_sha     : $head_sha"
echo "  tracked     : $tracked"
echo "  configured  : $configured_sha"
echo "  revision    : $revision"
echo "  build_dir   : $BUILD_DIR"
echo "  build_type  : $(cache_value CMAKE_BUILD_TYPE)"
echo "  cxx_standard: C++$(cache_value CMAKE_CXX_STANDARD)"
echo "  binaries:"
for name in gateway session gamelogic globalservice gamedb server; do
  path="$BUILD_DIR/test/$name"
  if [[ ! -f "$path" || ! -x "$path" ]]; then
    echo "    $name: (missing)"
    continue
  fi
  # 单目标构建后，其余文件可能仍是旧版本。只核对 SHA 字符串，不将其当成文件校验和。
  marker=unknown
  if [[ "$configured_sha" != unknown ]]; then
    if LC_ALL=C grep -aFq -- "$configured_sha" "$path"; then
      marker=present
    elif [[ $? == 1 ]]; then
      marker=absent
    fi
  fi
  echo "    $name: $(stat -c '%s %y' "$path") configured_sha=$marker"
done
