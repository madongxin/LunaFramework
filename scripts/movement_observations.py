#!/usr/bin/env python3
"""离线读取 FirstFPS 移动统计 JSON 与 AOI 停滞 JSONL。只输出聚合值。"""
import argparse
import json
import math
from collections import Counter


def movement(data):
    required = ('bot_count', 'move_sent', 'actual_send_hz')
    if any(k not in data for k in required):
        raise ValueError('expected BotMovementMetrics JSON')
    keys = required + ('bot_send_hz_samples', 'bot_send_hz_p50', 'bot_send_hz_p95',
                       'bot_send_hz_max', 'corrections', 'move_ack_ok', 'move_timeout',
                       'move_rejected', 'move_start_to_write_ms_p95')
    out = {key: data.get(key) for key in keys}
    if any(v is not None and (not math.isfinite(v) or v < 0) for v in out.values()):
        raise ValueError('invalid movement sample')
    if not out['bot_send_hz_samples']:
        for key in ('bot_send_hz_p50', 'bot_send_hz_p95', 'bot_send_hz_max'):
            out[key] = None
    n = out['bot_count']
    out['mean_hz_per_configured_bot'] = round(out['actual_send_hz'] / n, 4) if n else None
    return out


def distribution(values):
    if not values:
        return None
    values.sort()
    return {key: round(values[math.ceil(q * len(values)) - 1], 4)
            for key, q in [('p50', .50), ('p95', .95), ('p99', .99), ('max', 1)]}


def stalls(lines, start=None, end=None):
    # 同一实体可以出现在多个停滞帧。模型到最近权威点距离不能替代全量预测误差。
    reasons = Counter()
    gaps = []
    ages = []
    frames = 0
    for line in lines:
        if not line.strip():
            continue
        data = json.loads(line)
        if data.get('kind') == 'aoi_stall_trace':
            continue
        if start is not None and data['t'] < start:
            continue
        if end is not None and data['t'] >= end:
            continue
        rows = data['stalled']
        frames += 1
        for row in rows:
            reasons[row['reason']] += 1
            age = row.get('sample_age')
            if age is not None and math.isfinite(age) and age >= 0:
                ages.append(age)
            if row.get('has_authority') and row.get('poses', 0) > 0:
                x, _, z = row['transform']
                ax, az, _ = row['authority']
                distance = math.hypot(x - ax, z - az)
                if not math.isfinite(distance):
                    raise ValueError('non-finite position')
                gaps.append(distance)
    return dict(trace_frames=frames, observations=sum(reasons.values()), reasons=dict(reasons),
                samples_with_pose=len(gaps), stalled_render_to_authority_m=distribution(gaps),
                stalled_sample_age_s=distribution(ages))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--movement')
    parser.add_argument('--stalls')
    parser.add_argument('--trace-window', nargs=2, type=float, metavar=('START', 'END'),
                        help='filter trace t in seconds, start inclusive, end exclusive')
    args = parser.parse_args()
    if args.trace_window and (not args.stalls or not all(map(math.isfinite, args.trace_window))
                              or args.trace_window[0] >= args.trace_window[1]):
        parser.error('need --stalls and an increasing finite trace window')
    if not args.movement and not args.stalls:
        parser.error('provide --movement or --stalls')
    result = {}
    if args.movement:
        with open(args.movement, encoding='utf-8-sig') as handle:
            result['movement'] = movement(json.load(handle))
    if args.stalls:
        with open(args.stalls, encoding='utf-8-sig') as handle:
            result['stalls_only'] = stalls(handle, *(args.trace_window or []))
    print(json.dumps(result, indent=2, allow_nan=False))


if __name__ == '__main__':
    main()
