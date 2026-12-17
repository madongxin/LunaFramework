import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
from combat_coverage import report

start, end = '20261216 16:00:00', '20261216 16:05:00'
lines = [start + '.123 [release_skill] ' + s for s in
         ['recv player_id=1', 'ok player_id=1 hits=2', 'recv player_id=2',
          'ok player_id=4 hits=0', 'ok player_id=999 hits=1']]
lines.append(end + '.000 [release_skill] recv player_id=3')
data = report({1: None, 2: None, 3: dict(hunt_steps=4, in_range=0, no_target=4),
               4: None}, lines, start, end)
assert data['received_without_success'] == [2]
assert data['no_cast_observed'] == [3]
assert data['client_evidence']['never_found_target'] == [3]
assert data['success_without_observed_damage'] == [4]
assert data['immediate_damage'] == 1
from io import StringIO
from combat_coverage import evidence, read_bots
header = 'bot_index,player_id,hunt_steps,in_range,no_target,attempts,ok,no_skill_steps\n'
valid = '0,12,6,5,1,0,0,5\n'
roster, unbound = read_bots(StringIO(header + valid + '1,0,0,0,0,0,0,0\n'))
assert unbound == [1] and evidence(roster[12]) == 'no_eligible_skill'
assert evidence(dict(roster[12], attempts=2, rejected=2)) == 'rejected'
assert evidence(dict(roster[12], attempts=2, in_flight=1)) == 'pending_at_export'
assert evidence(dict(roster[12], attempts=2, ok=1)) == 'success'
try:
    read_bots(StringIO(header + valid + valid))
    raise AssertionError('duplicate accepted')
except ValueError:
    pass
from combat_coverage import bot_funnel
rows = {1: dict(roster[12], bot_index=3, ok=1, attempts=2),
        2: dict(roster[12], bot_index=1, in_range=0, no_target=6),
        3: dict(roster[12], bot_index=2, in_range=0, no_target=4)}
funnel = bot_funnel(rows, [4], {3})
assert funnel['client_success_pct'] == 25
assert funnel['indices']['never_found_target'] == [1]
assert funnel['indices']['never_in_range'] == [2]
assert funnel['indices']['client_ok_outside_or_missing_in_window'] == [3]
assert funnel['indices']['server_ok_without_client_ok'] == [2]
assert bot_funnel({}, [1], set())['no_target_step_pct'] is None

import json
import subprocess
import tempfile
with tempfile.TemporaryDirectory() as folder:
    csv_path, log_path = Path(folder) / 'roster.csv', Path(folder) / 'logic.log'
    csv_path.write_text(header + valid + '1,0,0,0,0,0,0,0\n')
    log_path.write_text(start + '.555 [release_skill] ok player_id=12 hits=1\n')
    cmd = [sys.executable, '-B', str(Path(__file__).resolve().parents[1] / 'scripts' / 'combat_coverage.py'),
           '--bots', str(csv_path), '--logic', str(log_path), '--start', start, '--end', end,
           '--require-pct']
    for pct, expected in [(50, 0), (51, 2)]:
        proc = subprocess.run(cmd + [str(pct)], stdout=subprocess.PIPE)
        assert proc.returncode == expected
        result = json.loads(proc.stdout)
        assert result['success_pct_all_bots'] == 50 and result['coverage_pass'] == (expected == 0)
assert funnel['expanded_hunt'] is None
from combat_coverage import expanded_hunt
sample = header.strip() + ',expanded_steps,expanded_hits\n' + valid.strip() + ',4,1\n'
bots, _ = read_bots(StringIO(sample))
assert bot_funnel(bots, [], set())['expanded_hunt'] == dict(
    bots=1, bots_with_hits=1, steps=4, hits=1, hit_step_pct=25)
assert expanded_hunt({1: dict(expanded_steps=0, expanded_hits=0)})['hit_step_pct'] is None
try:
    expanded_hunt({1: dict(expanded_steps=1, expanded_hits=2)})
    raise AssertionError('hits exceed attempts')
except ValueError:
    pass
print('combat_coverage_test PASS')
