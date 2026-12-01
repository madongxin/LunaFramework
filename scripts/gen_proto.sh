#!/usr/bin/env bash
# 预览 protobuf 的 C++ 生成物。正式构建由 CMake 写到
# ${CMAKE_BINARY_DIR}/generated/proto，不要把结果提交进源码树。
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

if ! command -v protoc >/dev/null 2>&1; then
  echo "protoc not found" >&2
  exit 1
fi

OUT="${1:-${ROOT}/build/generated/proto}"
if [[ "$OUT" != /* ]]; then
  OUT="${ROOT}/${OUT}"
fi
case "$OUT" in
  "$ROOT"/game|"$ROOT"/game/*|"$ROOT"/runtime|"$ROOT"/runtime/*|"$ROOT"/rocksdb|"$ROOT"/rocksdb/*)
    echo "refusing to write generated protobuf into the source tree: $OUT" >&2
    exit 1
    ;;
esac
mkdir -p "$OUT"
protoc -I proto --cpp_out="$OUT" proto/*.proto
echo "preview written to $OUT"
echo "CMake writes the files used by the build to <build>/generated/proto"
