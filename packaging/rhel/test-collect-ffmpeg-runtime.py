#!/usr/bin/env python3
"""Regression tests for RPM notice selection without a live RPM database."""
import contextlib
import hashlib
import io
import importlib.util
import pathlib
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location(
    'collector', pathlib.Path(__file__).with_name('collect-ffmpeg-runtime.py'))
collector = importlib.util.module_from_spec(spec)
spec.loader.exec_module(collector)


class NoticeTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = pathlib.Path(self.temp.name)
        self.output = self.root / 'out'
        self.package = 'codec-1-1.el9.x86_64'

    def file(self, name, data):
        path = self.root / name
        path.write_bytes(data)
        return path

    def collect(self, licenses=(), docs=()):
        def query(*args):
            self.assertEqual(args[:2], ('rpm', '-q'))
            self.assertEqual(args[3:], (self.package,))
            return '\n'.join(map(str, {'--licensefiles': licenses,
                                      '--docfiles': docs}[args[2]]))
        with patch.object(collector, 'run', side_effect=query):
            return collector.collect_notices(self.package, self.output)

    def test_select_and_hash_notices(self):
        license_file = self.file('LICENSE', b'license text\n')
        notice = self.file('NOTICE.txt', b'notice text\n')
        readme = self.file('README', b'not a notice')
        library = self.file('libcodec.so.1', b'\x7fELFpayload')
        link = self.root / 'COPYING'
        link.symlink_to(license_file)
        records = self.collect([license_file, link], [notice, license_file, readme, library])
        self.assertEqual(len(records), 3)
        for package, kind, name, digest in records:
            self.assertEqual(package, self.package)
            path = pathlib.Path(name)
            content = path.read_bytes()
            self.assertEqual(digest, hashlib.sha256(content).hexdigest())
            copied = self.output / package / path.relative_to('/')
            self.assertFalse(copied.is_symlink())
            self.assertEqual(copied.read_bytes(), content)
            self.assertEqual(kind, 'notice' if path == notice else 'license')
        self.assertEqual(len(list(p for p in self.output.rglob('*') if p.is_file())), 3)

    def test_no_individually_tagged_notices(self):
        self.assertEqual(self.collect(), [])

    def test_reject_elf(self):
        binary = self.file('LICENSE', b'\x7fELFpayload')
        with self.assertRaisesRegex(RuntimeError, 'Binary payload'):
            self.collect([binary])

    def test_reject_missing(self):
        with self.assertRaisesRegex(RuntimeError, 'Missing license'):
            self.collect([self.root / 'missing'])

    def test_omitted_documentation_notice_is_reported(self):
        with contextlib.redirect_stderr(io.StringIO()) as messages:
            self.assertEqual(self.collect(docs=[self.root / 'NOTICE']), [])
        self.assertIn('Optional documentation notice not installed', messages.getvalue())

    def test_reject_relative_path(self):
        with self.assertRaisesRegex(RuntimeError, 'Invalid notice path'):
            self.collect(['../LICENSE'])


if __name__ == '__main__':
    unittest.main()
