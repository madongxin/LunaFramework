#!/usr/bin/env python3
"""只读盘点日志空间并预估轮转保留策略，不修改日志。退出码 1 表示达到水位。"""
import argparse
import json
import os
import re
import time
from collections import defaultdict
from pathlib import Path

LOG = re.compile(r'(.+\.log)(?:\.([0-9]{8}-[0-9]{6}(?:\.[0-9]+)?))?')


def audit(root, keep, days, now):
    archives = defaultdict(list)
    active = 0
    active_by_role = defaultdict(int)
    for path in root.iterdir():
        match = LOG.fullmatch(path.name)
        if not match or path.is_symlink() or not path.is_file():
            continue
        try:
            st = path.stat()
        except FileNotFoundError:
            continue  # 与在线滚动相遇，下轮再统计
        if match[2]:
            archives[match[1]].append((int(st.st_mtime), path.name, st.st_size))
        else:
            active += st.st_size
            active_by_role[match[1]] += st.st_size
    total = 0
    candidates = {}
    for rows in archives.values():
        kept = 0
        for mtime, name, size in sorted(rows, reverse=True):
            total += size
            if (days and now - mtime > days * 86400) or (keep and kept >= keep):
                candidates[name] = size
            else:
                kept += 1
    # 轮转策略按文件前缀生效。只列归档候选，活动文件永远不进入候选列表。
    breakdown = {}
    for name in sorted(set(archives) | set(active_by_role)):
        rows = archives[name]
        breakdown[name] = dict(active=active_by_role[name], archives=len(rows),
                               archived=sum(row[2] for row in rows),
                               candidate=sum(row[2] for row in rows if row[1] in candidates))
    disk = os.statvfs(str(root))
    used = disk.f_blocks - disk.f_bfree
    pct = 100.0 * used / max(1, used + disk.f_bavail)
    return dict(active_bytes=active, archive_bytes=total, candidates=candidates,
                by_prefix=breakdown, usable_bytes=(used + disk.f_bavail) * disk.f_frsize,
                candidate_bytes=sum(candidates.values()), used_percent=round(pct, 2),
                available_bytes=disk.f_bavail * disk.f_frsize, keep=keep, days=days)


# 只读 /proc，不调用清理脚本。按 PID + 启动时刻匹配，排除窗口内重启的进程。
ROLES = {'gateway', 'session', 'globalservice', 'gamelogic', 'gamedb',
         'mysqld', 'redis-server', 'prometheus'}


def io_snapshot(proc=Path('/proc')):
    data = {}
    for folder in proc.iterdir():
        if not folder.name.isdigit():
            continue
        try:
            role = (folder / 'comm').read_text().strip()
            if role not in ROLES:
                continue
            stat = folder / 'stat'
            start = stat.read_text().rsplit(')', 1)[1].split()[19]
            counters = dict(line.split(': ', 1) for line in (folder / 'io').read_text().splitlines())
            if stat.read_text().rsplit(')', 1)[1].split()[19] != start:
                continue
            data[(role, folder.name, start)] = tuple(int(counters[k]) for k in
                                                      ('wchar', 'write_bytes', 'syscw'))
        except (OSError, ValueError, KeyError, IndexError, UnicodeError):
            continue
    return data


def io_rates(before, after, elapsed):
    if elapsed <= 0:
        raise ValueError('invalid sample period')
    roles = {}
    for key in sorted(before.keys() & after.keys()):
        diff = [b - a for a, b in zip(before[key], after[key])]
        if min(diff) < 0:
            continue
        row = roles.setdefault(key[0], [0, 0, 0, 0])
        for i, value in enumerate(diff):
            row[i] += value
        row[3] += 1
    return {k: dict(logical_Bps=round(a / elapsed, 2), storage_Bps=round(b / elapsed, 2),
                    write_calls_per_s=round(c / elapsed, 2), processes=n)
            for k, (a, b, c, n) in roles.items()}


def headroom(data, warn, growth=None, elapsed=None):
    # 与 df 一致，排除保留块。即使候选全部清理也可能无法恢复到水位以下。
    usable = data['usable_bytes']
    used = usable - data['available_bytes']
    margin = (usable * warn - used * 100) // 100
    required = max(0, (used * 100 - usable * warn) // 100 + 1)
    seconds = None
    if required:
        seconds = 0
    elif growth and growth > 0 and elapsed and elapsed > 0:
        seconds = round(margin * elapsed / growth, 1)
    return dict(bytes_to_below_warning=required,
                shortfall_after_candidates=max(0, required - data['candidate_bytes']),
                log_growth_only_seconds_to_warning=seconds)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--dir', type=Path, default=Path('log'))
    parser.add_argument('--keep', type=int, default=os.getenv('LUNASERVER_LOG_MAX_FILES', '14'))
    parser.add_argument('--days', type=int, default=os.getenv('LUNASERVER_LOG_MAX_AGE_DAYS', '14'))
    parser.add_argument('--warn', type=int, default=85)
    parser.add_argument('--sample-seconds', type=int, default=0,
                        help='optional 1..300 second per-role Linux IO sample')
    args = parser.parse_args()
    if not 0 <= args.sample_seconds <= 300:
        parser.error('sample duration must be 0..300 seconds')
    if not (0 <= args.keep <= 1000 and 0 <= args.days <= 3650 and 1 <= args.warn <= 100):
        parser.error('invalid retention or warning threshold')
    if args.sample_seconds:
        first = audit(args.dir, args.keep, args.days, int(time.time()))
        before = io_snapshot()
        started = time.monotonic()
        time.sleep(args.sample_seconds)
        after = io_snapshot()
        elapsed = time.monotonic() - started
    data = audit(args.dir, args.keep, args.days, int(time.time()))
    if args.sample_seconds:
        data['sample_seconds'] = round(elapsed, 3)
        data['io_by_role'] = io_rates(before, after, elapsed)
        data['log_net_growth_bytes'] = sum(data[k] - first[k] for k in ('active_bytes', 'archive_bytes'))
        data['io_unmatched'] = len(before.keys() ^ after.keys())
    data.update(headroom(data, args.warn, data.get('log_net_growth_bytes'),
                         data.get('sample_seconds')))
    data['warning'] = data['used_percent'] >= args.warn
    print(json.dumps(data, sort_keys=True))
    return int(data['warning'])


if __name__ == '__main__':
    raise SystemExit(main())
