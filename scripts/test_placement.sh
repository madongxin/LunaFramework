#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
# shellcheck disable=SC1090
source "$ROOT/scripts/test_isolation_env.sh"
require_test_isolation
cmake --build build --target placement_store_test map_line_test map_dungeon_test map_p3_test -j"$(nproc)"
"$ROOT/build/test/placement_store_test"
"$ROOT/build/test/map_line_test"
"$ROOT/build/test/map_dungeon_test"
"$ROOT/build/test/map_p3_test"
echo "test_placement.sh PASS"
