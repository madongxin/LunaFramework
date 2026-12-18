import os
import sys
import tempfile
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
from log_capacity import audit

with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    for name in ('a.log', 'a.log.20261216-100000', 'a.log.20261216-100000.1',
                 'a.log.old', 'b.log.20261216-100000'):
        (root / name).write_bytes(b'abc')
        os.utime(str(root / name), (100, 100))
    (root / 'link.log').symlink_to(root / 'a.log')
    data = audit(root, 1, 0, 200)
    assert data['active_bytes'] == 3 and data['archive_bytes'] == 9
    assert data['candidates'] == {'a.log.20261216-100000': 3}
    assert audit(root, 0, 1, 86500)['candidate_bytes'] == 0
    assert audit(root, 0, 1, 86501)['candidate_bytes'] == 9
    assert len(list(root.iterdir())) == 6
    assert data['by_prefix']['a.log'] == dict(active=3, archives=2, archived=6, candidate=3)
    assert data['by_prefix']['b.log']['active'] == 0
    assert data['by_prefix']['b.log']['candidate'] == 0
from log_capacity import headroom
space = dict(usable_bytes=10000, available_bytes=2000, candidate_bytes=300)
assert headroom(space, 85, 100, 2)['log_growth_only_seconds_to_warning'] == 10
assert headroom(space, 85, -1, 2)['log_growth_only_seconds_to_warning'] is None
assert headroom(space, 80)['bytes_to_below_warning'] == 1
assert headroom(space, 75)['shortfall_after_candidates'] == 201
from log_capacity import io_snapshot, io_rates
with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    item = root / '123'
    item.mkdir()
    (item / 'comm').write_text('gateway\n')
    (item / 'stat').write_text('123 (gateway) S ' + '0 ' * 18 + '1234')
    (item / 'io').write_text('wchar: 200\nwrite_bytes: 80\nsyscw: 5\n')
    first = io_snapshot(root)
    assert first == {('gateway', '123', '1234'): (200, 80, 5)}
    (item / 'io').write_text('wchar: 260\nwrite_bytes: 100\nsyscw: 11\n')
    second = io_snapshot(root)
    assert io_rates(first, second, 2)['gateway']['storage_Bps'] == 10
    assert io_rates(second, first, 2) == {}
    (item / 'stat').write_text('123 (gateway) S ' + '0 ' * 18 + '9999')
    assert io_rates(first, io_snapshot(root), 2) == {}
print('log_capacity_test PASS')
