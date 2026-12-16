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
print('combat_coverage_test PASS')
