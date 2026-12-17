#!/usr/bin/env python3
"""核对施法覆盖率。时间使用日志时钟，左闭右开。名单优先用 FirstFPS combat-bots CSV。"""
import argparse
import csv
import datetime
import json
import re
from collections import defaultdict

STAMP = re.compile(r'(\d{8} \d\d:\d\d:\d\d)\.')
LOGOUT = re.compile(r'Gateway logout orchestrated player=(\d+)\b')
CAST = re.compile(r'\[release_skill\] (recv|ok) player_id=(\d+)\b')
HITS = re.compile(r'\bhits=(\d+)')


def records(lines, start, end, pattern):
    for line in lines:
        match = pattern.search(line)
        if not match:
            continue
        stamp = STAMP.search(line)
        if stamp and start <= stamp[1] < end:
            yield match, line


def reason(row):
    if not row:
        return 'no_client_sample'
    for key, label in [('hunt_steps', 'no_hunt_step'), ('in_range', 'never_in_range'),
                       ('attempts', 'no_attempt'), ('ok', 'no_client_success')]:
        if int(row[key]) == 0:
            if key == 'in_range' and int(row['no_target']) == int(row['hunt_steps']):
                return 'never_found_target'
            return label
    return 'client_reports_success'


def evidence(row):
    # 一次导出是累积快照。只归类明确证据，多个原因并存时不猜唯一根因。
    if not row:
        return 'no_client_sample'
    count = lambda key: int(row.get(key, 0))
    if count('ok'):
        return 'success'
    if not count('hunt_steps'):
        if count('disabled_steps'):
            return 'hunt_disabled_observed'
        if count('dead_steps'):
            return 'dead_observed'
        return 'no_hunt_step'
    if not count('in_range'):
        return reason(row)
    if not count('attempts'):
        if count('no_skill_steps') == count('in_range'):
            return 'no_eligible_skill'
        if count('throttled_steps') == count('in_range'):
            return 'cooldown_or_in_flight'
        return 'no_attempt'
    if count('in_flight'):
        return 'pending_at_export'
    for key in ('rejected', 'no_body', 'errors', 'cancelled'):
        if count(key) == count('attempts'):
            return key
    return 'mixed_or_incomplete'


def read_bots(stream):
    rows = csv.DictReader(stream)
    required = {'bot_index', 'player_id', 'hunt_steps', 'in_range', 'no_target', 'attempts', 'ok'}
    if not required.issubset(rows.fieldnames or []):
        raise ValueError('expected combat-bots CSV')
    roster, unbound, indices = {}, [], set()
    for row in rows:
        index, pid = int(row['bot_index']), int(row['player_id'])
        if index in indices or pid in roster or pid < 0:
            raise ValueError('duplicate bot or player, or negative player ID')
        indices.add(index)
        if not pid:
            unbound.append(index)
            continue
        roster[pid] = row
    return roster, sorted(unbound)


def expanded_hunt(roster):
    # 老版 CSV 缺少实验字段，不能记成扩圈零命中。只统计已绑定的机器人。
    steps = hits = participants = found = 0
    if not roster:
        return None
    for row in roster.values():
        if 'expanded_steps' not in row and 'expanded_hits' not in row:
            return None
        n, h = int(row.get('expanded_steps', -1)), int(row.get('expanded_hits', -1))
        if not 0 <= h <= n:
            raise ValueError('invalid expanded hunt counts')
        participants += n > 0
        found += h > 0
        steps += n
        hits += h
    return dict(bots=participants, bots_with_hits=found, steps=steps, hits=hits,
                hit_step_pct=round(100 * hits / steps, 2) if steps else None)


def bot_funnel(roster, unbound, server_ok):
    """全程 CSV 与日志窗口分列。各阶段使用机器人数量，不以施法次数代替人数。"""
    totals = defaultdict(int)
    groups = defaultdict(list)
    for pid, row in roster.items():
        for key in ('hunt_steps', 'no_target', 'in_range', 'attempts', 'ok'):
            totals[key] += int(row[key])
        index = int(row['bot_index'])
        if int(row['ok']):
            groups['client_ok'].append(index)
            if pid not in server_ok:
                groups['client_ok_outside_or_missing_in_window'].append(index)
        else:
            groups[evidence(row)].append(index)
            if pid in server_ok:
                groups['server_ok_without_client_ok'].append(index)
    total = len(roster) + len(unbound)
    return dict(total=total, unbound=unbound, steps=dict(totals),
                expanded_hunt=expanded_hunt(roster),
                no_target_step_pct=round(100 * totals['no_target'] / totals['hunt_steps'], 2)
                if totals['hunt_steps'] else None,
                client_success_pct=round(100 * len(groups['client_ok']) / total, 2) if total else None,
                indices={k: sorted(v) for k, v in groups.items()})


def report(roster, lines, start, end):
    recv, ok, hits = set(), set(), set()
    for match, line in records(lines, start, end, CAST):
        pid = int(match[2])
        if pid not in roster:
            continue
        if match[1] == 'recv':
            recv.add(pid)
        else:
            ok.add(pid)
            damage = HITS.search(line)
            if damage and int(damage[1]):
                hits.add(pid)
    missing = set(roster) - recv - ok
    reasons = defaultdict(list)
    for pid in sorted(missing):
        reasons[reason(roster[pid])].append(pid)
    groups = defaultdict(list)
    for pid in sorted(roster):
        if roster[pid]:
            groups[evidence(roster[pid])].append(pid)
    return dict(server_ok_players=sorted(ok), client_cumulative_groups=dict(groups),
                server_success_pct=round(100 * len(ok) / len(roster), 2) if roster else None,
                players=len(roster), received=len(recv), succeeded=len(ok),
                immediate_damage=len(hits), no_cast_observed=sorted(missing),
                client_evidence=dict(reasons), received_without_success=sorted(recv - ok),
                success_without_receive=sorted(ok - recv),
                success_without_observed_damage=sorted(ok - hits))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--start', required=True, help='YYYYMMDD HH:MM:SS')
    parser.add_argument('--end', required=True, help='exclusive')
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument('--bots', help='FirstFPS combat-bots-*.csv')
    group.add_argument('--gateway', help='fallback: players logging out during window')
    parser.add_argument('--logic', action='append',
                        help='repeat for rotated logs, defaults to log/gamelogic.log')
    parser.add_argument('--require-pct', type=int, choices=range(101), metavar='0..100',
                        help='optional minimum server success percentage across all bots')
    args = parser.parse_args()
    if args.require_pct is not None and not args.bots:
        parser.error('--require-pct needs the actual bot roster')
    for value in (args.start, args.end):
        if datetime.datetime.strptime(value, '%Y%m%d %H:%M:%S').strftime('%Y%m%d %H:%M:%S') != value:
            parser.error('use fixed width timestamps')
    if args.start >= args.end:
        parser.error('empty window')
    unbound = []
    if args.bots:
        with open(args.bots, encoding='utf-8-sig') as stream:
            roster, unbound = read_bots(stream)
    else:
        with open(args.gateway, errors='replace') as stream:
            roster = {int(m[1]): None for m, _ in records(stream, args.start, args.end, LOGOUT)}
    if not roster and not unbound:
        parser.error('empty roster')

    def lines():
        for path in args.logic or ['log/gamelogic.log']:
            with open(path, errors='replace') as stream:
                yield from stream

    result = report(roster, lines(), args.start, args.end)
    if args.bots:
        result['bot_funnel'] = bot_funnel(roster, unbound, set(result['server_ok_players']))
        threshold = args.require_pct
        if threshold is not None:
            result['required_server_pct'] = threshold
            result['coverage_pass'] = 100 * result['succeeded'] >= threshold * (len(roster) + len(unbound))
        result['unbound_bot_indices'] = unbound
        result['bots_total'] = len(roster) + len(unbound)
        result['success_pct_all_bots'] = round(100 * result['succeeded'] / result['bots_total'], 2)
    result['roster'] = 'client' if args.bots else 'logout_proxy'
    print(json.dumps(result, indent=2, sort_keys=True))
    if result.get('coverage_pass') is False:
        raise SystemExit(2)


if __name__ == '__main__':
    main()
