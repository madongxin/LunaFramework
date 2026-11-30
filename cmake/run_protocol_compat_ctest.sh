#!/usr/bin/env bash
# ctest 入口：与 scripts/test_unit.sh 里 protocol_compat_test 的参数一致。
# 先导出一份 descriptor，再拿已发布的 v1 和这份导出做比较。
set -euo pipefail
ROOT="${1:?root}"
BIN="${2:?protocol_compat_test}"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
"$ROOT/scripts/export_unity_protocol.sh" "$OUT"
exec "$BIN" "$ROOT/docs/protocol/published/v1/game.desc" "$OUT/game.desc"
