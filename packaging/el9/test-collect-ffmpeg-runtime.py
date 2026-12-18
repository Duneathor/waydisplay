#!/usr/bin/env python3
"""Regression tests for RPM notice selection without a live RPM database."""
import contextlib
import hashlib
import io
import importlib.util
import pathlib
import stat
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
            self.assertEqual(stat.S_IMODE(copied.stat().st_mode), 0o644)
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


class LibraryTests(unittest.TestCase):
    def test_collected_elf_is_executable_and_soname_is_preserved(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            library = root / 'libavcodec.so.61.0.0'
            library.write_bytes(b'\x7fELFfixture')
            library.chmod(0o644)
            for module in ('libavcodec', 'libavutil', 'libswscale'):
                (root / (module + '.so')).symlink_to(library.name)

            def query(*args):
                if args[0] == 'pkg-config':
                    return str(root)
                if args[0] == 'ldd':
                    return ''
                if args[0] == 'readelf':
                    return '(SONAME) Library soname: [libavcodec.so.61]'
                if args[0] == '/usr/lib/rpm/elfdeps':
                    return 'libavcodec.so.61()(64bit)'
                self.fail(f'Unexpected command: {args}')

            with patch.object(collector, 'run', side_effect=query), \
                    patch.object(collector, 'owner', return_value=(
                        'codec', '1', '1', 'x86_64', 'RPM Fusion',
                        'codec.src.rpm', 'LGPL-2.1-or-later')), \
                    patch.object(collector, 'collect_notices', return_value=[]):
                collector.collect(root / 'out')
            copied = root / 'out' / 'lib' / library.name
            self.assertEqual(stat.S_IMODE(copied.stat().st_mode), 0o755)
            self.assertEqual(copied.read_bytes(), library.read_bytes())
            soname = copied.with_name('libavcodec.so.61')
            self.assertTrue(soname.is_symlink())
            self.assertEqual(soname.resolve(), copied)
            self.assertEqual(stat.S_IMODE(library.stat().st_mode), 0o644)


if __name__ == '__main__':
    unittest.main()
