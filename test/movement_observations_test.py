import json
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
from movement_observations import movement, stalls

out = movement(dict(bot_count=200, move_sent=2000, actual_send_hz=1000, bot_send_hz_p95=0))
assert out['mean_hz_per_configured_bot'] == 5 and out['bot_send_hz_p95'] is None
assert movement(dict(bot_count=0, move_sent=0, actual_send_hz=0))['mean_hz_per_configured_bot'] is None
row = dict(reason='render_stall', poses=1, sample_age=.3, has_authority=True,
           transform=[1, 80, 3], authority=[4, 7, 90])
out = stalls([json.dumps(dict(kind='aoi_stall_trace')),
              json.dumps(dict(stalled=[row, dict(row, poses=0, sample_age=-1)]))])
assert out['observations'] == 2 and out['samples_with_pose'] == 1
assert out['stalled_render_to_authority_m']['p95'] == 5
assert out['stalled_sample_age_s']['p50'] == .3
assert stalls([json.dumps(dict(t=t, stalled=[row])) for t in (1, 2, 3)], 2, 3)['observations'] == 1
assert stalls([])['stalled_render_to_authority_m'] is None
print('movement_observations_test PASS')
