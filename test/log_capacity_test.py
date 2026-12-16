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
print('log_capacity_test PASS')
