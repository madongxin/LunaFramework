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
print('combat_coverage_test PASS')
