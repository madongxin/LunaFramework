#!/usr/bin/env python3
"""离线估算。输入两个时间点同一批 Gateway 的 /metrics 文本文件，不联网，不调用 tc。"""
import argparse
import json
import re
from decimal import Decimal

SERIES = re.compile(r'^lunaserver_tx_(frames|bytes)_by_frame\{frame="([^"]+)"\}\s+(\S+)')


def snapshot(lines):
    data = {}
    for line in lines:
        match = SERIES.match(line)
        if not match:
            continue
        key = (match[1], match[2])
        amount = Decimal(match[3])
        if key in data or not amount.is_finite() or amount < 0 or amount != int(amount):
            raise ValueError('duplicate or invalid sample')
        data[key] = int(amount)
    if not data:
        raise ValueError('missing frame counters')
    return data


def delta(before, after):
    result = {}
    for key in before.keys() | after.keys():
        diff = after.get(key, 0) - before.get(key, 0)
        if diff < 0:
            raise ValueError('counter reset or missing series; use another interval')
        result[key] = diff
    return result


def estimate(windows, seconds):
    if seconds <= 0 or not windows:
        raise ValueError('positive duration and at least one gateway required')
    frames, size = 0, 0
    totals = {}
    for data in windows:
        for kind, name in data:
            if kind != 'frames':
                if ('frames', name) not in data and data[kind, name]:
                    raise ValueError('missing frame count')
                continue
            count = data[kind, name]
            payload = data.get(('bytes', name), 0)
            if bool(count) != bool(payload):
                raise ValueError('incomplete frame series')
            frames += count
            size += payload
            n, b = totals.get(name, (0, 0))
            totals[name] = n + count, b + payload
    # 计数的是服务端已接受的帧。没有被拒帧的长度、重传及实际 TCP 合包信息。
    # 每帧 66 字节与项目旧估算一致，并非线上实际协议头开销或总需求上界。
    mbps = lambda n: n * 8 / (seconds * 1000000)
    demand = mbps(size + frames * 66)
    breakdown = {}
    for name, (count, length) in sorted(totals.items(), key=lambda row: -row[1][1]):
        # 每帧少 1 字节时的理论收益。保留帧数、确认频率和 TCP 分段假设。
        breakdown[name] = dict(frames=count, bytes=length, fps=round(count / seconds, 2),
                               avg_frame_bytes=round(length / count, 2) if count else None,
                               framed_mbps=round(mbps(length), 5),
                               share_pct=round(100 * length / size, 2) if size else None,
                               mbps_per_byte_saved=round(mbps(count), 6))
    scenarios = []
    for cap in (2.6, 5, 10):
        scenarios.append(dict(assumed_mbps=cap, estimated_load_pct=round(100 * demand / cap, 2),
                              margin_mbps=round(cap - demand, 4)))
    return dict(seconds=seconds, gateways=len(windows), accepted_frames=frames,
                framed_mbps=round(mbps(size), 4), estimated_mbps=round(demand, 4),
                by_frame=breakdown, simulation_only=True, scenarios=scenarios)


def game_queue(lines):
    # 仅取游戏子队列；根队列还包含 SSH、管理端和其他业务。
    counters = []
    game = False
    for line in lines:
        if line.startswith('qdisc '):
            game = '1:10' in line.split() and 'parent' in line.split()
        elif game and line.strip().startswith('Sent '):
            m = re.search(r'Sent (\d+) bytes (\d+) pkt \(dropped (\d+),', line)
            if not m:
                raise ValueError('invalid game qdisc counters')
            counters.append(tuple(map(int, m.groups())))
            game = False
    if len(counters) != 1:
        raise ValueError('need one game qdisc with parent 1:10')
    return counters[0]


def calibrate(result, before, after):
    sent, packets, drops = [b - a for a, b in zip(before, after)]
    if min(sent, packets, drops) < 0:
        raise ValueError('game qdisc reset; use another interval')
    seconds = result['seconds']
    frames = result['accepted_frames']
    payload = sum(x['bytes'] for x in result['by_frame'].values())
    # 含重传、合包、队列跨窗效应，不能把残差当作每帧 TCP 头长度。
    return dict(sent_bytes=sent, packets=packets, dropped=drops,
                sent_mbps=round(sent * 8 / seconds / 1e6, 5),
                dropped_pct=round(100 * drops / (packets + drops), 4) if packets + drops else None,
                residual_bytes_per_frame=round((sent - payload) / frames, 3) if frames else None,
                estimate_minus_sent_bytes=payload + frames * 66 - sent)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--seconds', type=int, required=True)
    p.add_argument('--pair', nargs=2, action='append', required=True, metavar=('BEFORE', 'AFTER'))
    p.add_argument('--qdisc', nargs=2, metavar=('BEFORE', 'AFTER'),
                   help='matching host tc -s qdisc snapshots, all Gateways once')
    args = p.parse_args()
    windows = []
    for start, end in args.pair:
        with open(start, encoding='utf8') as a, open(end, encoding='utf8') as b:
            windows.append(delta(snapshot(a), snapshot(b)))
    result = estimate(windows, args.seconds)
    count = result['by_frame'].get('move_reply', {}).get('frames', 0)
    # 假设每个回包均带顶层 ok，实际失败帧不能省略错误信息。
    result['move_reply_ok_upper_mbps'] = round(count * 4 * 8 / args.seconds / 1e6, 6)
    if args.qdisc:
        with open(args.qdisc[0], encoding='utf8') as a, open(args.qdisc[1], encoding='utf8') as b:
            result['game_qdisc'] = calibrate(result, game_queue(a), game_queue(b))
    print(json.dumps(result, indent=2))


if __name__ == '__main__':
    main()
