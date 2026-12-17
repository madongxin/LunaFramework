import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
from egress_scenarios import snapshot, delta, estimate

a = snapshot(['lunaserver_tx_frames_by_frame{frame="reply"} 0'])
b = snapshot(['lunaserver_tx_frames_by_frame{frame="reply"} 10000',
              'lunaserver_tx_bytes_by_frame{frame="reply"} 340000'])
result = estimate([delta(a, b), delta(a, b)], 4)
assert result['estimated_mbps'] == 4 and result['framed_mbps'] == 1.36
assert [s['margin_mbps'] for s in result['scenarios']] == [-1.4, 1, 6]
assert estimate([delta(a, a)], 4)['estimated_mbps'] == 0
for invalid in [lambda: delta(b, a), lambda: estimate([b], 0),
                lambda: estimate([{('frames', 'reply'): 12}], 1)]:
    try:
        invalid()
        raise AssertionError('invalid input accepted')
    except ValueError:
        pass
mixed = estimate([b, {('frames', 'reply'): 2000, ('bytes', 'reply'): 20000,
                      ('frames', 'aoi'): 300, ('bytes', 'aoi'): 120000}], 2)['by_frame']
assert mixed['reply'] == dict(frames=12000, bytes=360000, fps=6000, avg_frame_bytes=30,
                              framed_mbps=1.44, share_pct=75, mbps_per_byte_saved=0.048)
assert estimate([delta(a, a)], 4)['by_frame']['reply']['share_pct'] is None
from egress_scenarios import calibrate, game_queue
lines = ['qdisc htb 1: root', ' Sent 888 bytes 8 pkt (dropped 0, overlimits 0)',
         'qdisc fq_codel 10: parent 1:10 limit 10240p',
         ' Sent 2000000 bytes 9900 pkt (dropped 100, overlimits 0)']
q = game_queue(lines)
assert calibrate(result, (0, 0, 0), q) == dict(
    sent_bytes=2000000, packets=9900, dropped=100, sent_mbps=4, dropped_pct=1,
    residual_bytes_per_frame=66, estimate_minus_sent_bytes=0)
for invalid in [lambda: game_queue(lines[:2]), lambda: game_queue(lines * 2),
                lambda: calibrate(result, q, (1, 1, 1))]:
    try:
        invalid()
        raise AssertionError('bad qdisc accepted')
    except ValueError:
        pass
print('egress_scenarios_test PASS')
