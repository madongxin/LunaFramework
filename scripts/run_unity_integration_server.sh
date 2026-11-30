#!/usr/bin/env bash
# Unity 联调专用集群：GW×2 Session/Auth×2 GameLogic×2 GlobalService GameDB×2
# 默认 run/unity-e2e，避免与 run/e2e 冲突。
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
export LUNASERVER_RUN_DIR="${LUNASERVER_RUN_DIR:-$ROOT/run/unity-e2e}"
export LUNASERVER_FORMAL="${LUNASERVER_FORMAL:-1}"
exec "$ROOT/scripts/run_e2e_cluster.sh"
