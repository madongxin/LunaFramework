#!/usr/bin/env bash
# 阶段 0+ 单元测试（失败立即退出，禁止吞错）
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
BIN="${ROOT}/build/test"

run_one() {
  local name="$1"
  shift
  if [[ ! -x "$BIN/$name" ]]; then
    echo "ERROR missing binary: $BIN/$name (build first)" >&2
    exit 1
  fi
  echo "== $name =="
  "$BIN/$name" "$@"
}

run_one reactor_unit_test
run_one reactor_integration_test --small-push
run_one message_route_test
run_one map_placement_test
run_one map_static_data_test
run_one aoi_visibility_test
run_one aoi_move_policy_test
run_one aoi_move_frame_size_test
LUNASERVER_MOVE_COMPACT_REPLY=1 run_one aoi_move_frame_size_test
LUNASERVER_MOVE_COMPACT_REPLY=10 run_one aoi_move_frame_size_test
run_one aoi_park_rotation_test
LUNASERVER_AOI_NEAR_PRIORITY=1 run_one aoi_park_rotation_test
run_one aoi_leave_slot_test
run_one map_runtime_aoi_test
run_one leave_pending_audit_test
run_one stalled_conn_test
run_one egress_frame_metrics_test
run_one egress_enforce_test
run_one aoi_viewer_layer_test
run_one aoi_token_bucket_test
run_one reply_classify_test
run_one aoi_extrapolate_tick_test
LUNASERVER_AOI_FAR_TURN=1 run_one aoi_extrapolate_tick_test
LUNASERVER_AOI_FAR_TURN=1 run_one map_runtime_aoi_test
run_one aoi_subscription_invariant_test
run_one aoi200_subscription_test
run_one login_admission_test
run_one bot_login_wave_test
python3 -B test/log_capacity_test.py
python3 -B test/combat_coverage_test.py
python3 -B test/movement_observations_test.py
python3 -B test/egress_scenarios_test.py
run_one safe_position_throttle_test
run_one player_serial_queue_test
run_one player_serial_shutdown_test
run_one secure_random_test
run_one item_mutation_key_test
run_one asset_dirty_consistency_test
run_one auth_session_boundary_test
run_one phase1_gateway_boundary_test
run_one phase1_correctness_test
run_one trusted_player_id_test
run_one placement_authority_test
run_one placement_formal_fence_test
run_one entity_snapshot_writer_test
run_one combat_push_queue_test
run_one combat_event_writer_test
run_one command_policy_test
run_one command_route_table_test
run_one client_protocol_test
# 协议导出：未改 proto 时 game.proto SHA-256 稳定；与已发布 descriptor 兼容
proto_a="$(mktemp -d)"
proto_b="$(mktemp -d)"
"$ROOT/scripts/export_unity_protocol.sh" "$proto_a"
"$ROOT/scripts/export_unity_protocol.sh" "$proto_b"
if ! diff -q "$proto_a/game.proto.sha256" "$proto_b/game.proto.sha256" >/dev/null; then
  echo "ERROR: export_unity_protocol.sh proto hash not stable" >&2
  exit 1
fi
PUB="$ROOT/docs/protocol/published/v1/game.desc"
[[ -f "$PUB" ]] || { echo "ERROR: missing published descriptor $PUB" >&2; exit 1; }
run_one protocol_compat_test "$PUB" "$proto_a/game.desc"
python3 - "$proto_a/protocol_manifest.json" <<'PY' || exit 1
import json, sys
m = json.load(open(sys.argv[1]))
for k in ("server_commit", "protocol_version", "min_supported_protocol_version",
          "schema_sha256", "descriptor_sha256", "frame_format", "max_frame_bytes",
          "protoc_version", "required_types"):
    assert k in m, k
assert isinstance(m["required_types"], list) and "ClientHelloReq" in m["required_types"]
assert "MapManifestEntry" in m["required_types"]
assert "SessionReplacedNotify" in m["required_types"]
print("unit export manifest fields ok")
PY
rm -rf "$proto_a" "$proto_b"
# Unity 跨仓库契约：未设置 LUNA_REPO 时 NOT RUN，不阻塞普通单元测试。
"$ROOT/scripts/check_luna_protocol_contract.sh"
run_one protocol_handshake_test
run_one utf8_text_test
run_one gateway_overload_test
run_one phase2_transfer_snapshot_test
run_one world_snapshot_test
run_one player_serial_async_test
run_one phase1_channel_hold_test
run_one channel_snapshot_race_test
run_one gateway_identity_config_test
run_one gateway_rpc_call_test
run_one gateway_disconnect_async_test
run_one gateway_conn_race_test
run_one push_admit_test
run_one reliable_outbox_test
run_one control_outbox_test
if curl -sf --max-time 2 http://127.0.0.1:9090/-/ready >/dev/null; then
  python3 "$ROOT/test/monitor_promql_test.py"
else
  echo "monitor_promql_test NOT_RUN (prometheus :9090 not ready)"
fi
run_one ops_metrics_golden_test
python3 "$ROOT/test/game_include_direction_test.py"
python3 "$ROOT/test/prometheus_alert_rules_test.py"
run_one mail_store_receipt_test
run_one schema_migration_test
run_one log_retention_test
run_one maintenance_gm_audit_test
run_one trace_context_test
run_one crash_handler_test
run_one config_table_center_test
run_one combat_calculator_test
run_one combat_skill_flow_test
LUNASERVER_MONSTER_BUFF_SCOPE=1 run_one combat_skill_flow_test
LUNASERVER_MONSTER_BUFF_SCOPE=1 LUNASERVER_COMBAT_BATCH_PUSH=1 run_one combat_skill_flow_test
run_one account_characters_test
run_one archer_profession_test
run_one monster_ai_fsm_test
run_one economy_ledger_test
run_one node_drain_and_failover_test
run_one ops_polish_test
run_one formal_failpoint_gate_test
run_one gateway_logout_policy_test
run_one discovery_ha_test
run_one push_replay_cache_test
run_one password_hash_test
run_one service_health_test
run_one formal_mysql_boundary_test
run_one redis_pool_acquire_test
run_one detach_join_test
run_one listen_bind_policy_test
# 协议导出：未改 proto 时 game.proto SHA-256 稳定
# phase3_discovery_test / phase3_gamedb_asset_test：依赖 Redis/MySQL，见 test_integration.sh
# session_store_test / placement_store_test 依赖 Redis：scripts/test_placement.sh / test_integration.sh
echo "test_unit.sh PASS"
