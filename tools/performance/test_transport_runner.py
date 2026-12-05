import csv
from pathlib import Path
import tempfile
import unittest

from transport_runner import FIELDS, snapshots, validate


class TransportResults(unittest.TestCase):
    def test_accounting(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'result.csv'
            row = dict(zip(FIELDS, '1,udp,0,0,1000,512,8,8,8,7,0,0,0,0,3584,1,0,8,4096,4096,8,8'.split(',')))
            def write():
                with path.open('w', newline='') as out:
                    writer = csv.DictWriter(out, fieldnames=FIELDS)
                    writer.writeheader(); writer.writerow(row)
            write()
            self.assertEqual(validate(path, 'udp', 0)['peer_validated'], '7')
            row['payload_bytes'] = '4096'; write()
            with self.assertRaises(ValueError):
                validate(path, 'udp', 0)

    def test_snapshots(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'run.log'
            path.write_text('wd_perf_phase warmup 0\nwd_uring_perf owner=server_tcp_begin bytes=0 completions=0\n'
                            'wd_perf_phase measure 0\nwd_uring_perf owner=server_tcp_begin bytes=1 completions=2 pending=4\n'
                            'wd_uring_perf owner=server_tcp_end bytes=10 completions=5 pending=0\n'
                            'wd_uring_perf owner=wd_async_tcp bytes=100 completions=20\n')
            self.assertEqual(snapshots(path, 'tcp-server', 1)['server_tcp']['delta'], {'bytes': 9, 'completions': 3})
            with self.assertRaises(ValueError):
                snapshots(path, 'tcp-server', 0)
            with self.assertRaises(ValueError):
                snapshots(path, 'udp', 1)


if __name__ == '__main__':
    unittest.main()
