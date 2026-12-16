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
    return dict(players=len(roster), received=len(recv), succeeded=len(ok),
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
    parser.add_argument('--logic', default='log/gamelogic.log')
    args = parser.parse_args()
    for value in (args.start, args.end):
        if datetime.datetime.strptime(value, '%Y%m%d %H:%M:%S').strftime('%Y%m%d %H:%M:%S') != value:
            parser.error('use fixed width timestamps')
    if args.start >= args.end:
        parser.error('empty window')
    roster = {}
    if args.bots:
        with open(args.bots, encoding='utf-8-sig') as stream:
            for row in csv.DictReader(stream):
                pid = int(row['player_id'])
                if pid <= 0 or pid in roster:
                    parser.error('missing or duplicate player_id in client report')
                roster[pid] = row
    else:
        with open(args.gateway, errors='replace') as stream:
            roster = {int(m[1]): None for m, _ in records(stream, args.start, args.end, LOGOUT)}
    if not roster:
        parser.error('empty roster')
    with open(args.logic, errors='replace') as stream:
        result = report(roster, stream, args.start, args.end)
    result['roster'] = 'client' if args.bots else 'logout_proxy'
    print(json.dumps(result, indent=2, sort_keys=True))


if __name__ == '__main__':
    main()
