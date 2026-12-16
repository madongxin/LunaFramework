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
    disk = os.statvfs(str(root))
    used = disk.f_blocks - disk.f_bfree
    pct = 100.0 * used / max(1, used + disk.f_bavail)
    return dict(active_bytes=active, archive_bytes=total, candidates=candidates,
                candidate_bytes=sum(candidates.values()), used_percent=round(pct, 2),
                available_bytes=disk.f_bavail * disk.f_frsize, keep=keep, days=days)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--dir', type=Path, default=Path('log'))
    parser.add_argument('--keep', type=int, default=os.getenv('LUNASERVER_LOG_MAX_FILES', '14'))
    parser.add_argument('--days', type=int, default=os.getenv('LUNASERVER_LOG_MAX_AGE_DAYS', '14'))
    parser.add_argument('--warn', type=int, default=85)
    args = parser.parse_args()
    if not (0 <= args.keep <= 1000 and 0 <= args.days <= 3650 and 1 <= args.warn <= 100):
        parser.error('invalid retention or warning threshold')
    data = audit(args.dir, args.keep, args.days, int(time.time()))
    data['warning'] = data['used_percent'] >= args.warn
    print(json.dumps(data, sort_keys=True))
    return int(data['warning'])


if __name__ == '__main__':
    raise SystemExit(main())
