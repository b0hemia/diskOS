# SPDX-License-Identifier: GPL-3.0-or-later
"""The macOS freeze keeps only the vendored arm64 libusb and refuses a build without it."""
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'build'))
import macos_inputs

DEST = 'vendor/macos-arm64/lib/libusb-1.0.0.dylib'


class LibusbFilterTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.lib = self.root / 'vendor/macos-arm64/lib'
        self.lib.mkdir(parents=True)
        self.file = self.lib / 'libusb-1.0.0.dylib'
        self.file.write_bytes(b'vendor')
        self.host = self.root / 'host'
        self.host.mkdir()
        (self.host / 'libusb-1.0.dylib').write_bytes(b'host')
        self.vendor = (DEST, str(self.file), 'BINARY')
        self.other = ('liblzma.5.dylib', '/usr/local/lib/liblzma.5.dylib', 'BINARY')

    def keep(self, binaries, datas=()):
        return macos_inputs.keep_vendor_libusb(binaries, list(datas), self.lib, DEST)

    def test_homebrew_libusb_dropped_vendor_kept(self):
        brew = ('libusb-1.0.dylib', str(self.host / 'libusb-1.0.dylib'), 'BINARY')
        got, _ = self.keep([self.vendor, brew, self.other])
        self.assertEqual(got, [self.vendor, self.other])

    def test_host_symlink_and_uppercase_candidate_dropped(self):
        (self.host / 'libusb-1.0.0.dylib').symlink_to('libusb-1.0.dylib')
        (self.host / 'LIBUSB-1.0.dylib').write_bytes(b'host')
        entries = [self.vendor,
                   ('libusb-1.0.0.dylib', str(self.host / 'libusb-1.0.0.dylib'), 'BINARY'),
                   ('LIBUSB-1.0.dylib', str(self.host / 'LIBUSB-1.0.dylib'), 'BINARY'),
                   ('libusb-1.0.dylib', '/opt/homebrew/lib/libusb-1.0.dylib', 'BINARY')]
        got, _ = self.keep(entries)
        self.assertEqual(got, [self.vendor])

    def test_link_to_vendored_binary_survives_host_link_dropped(self):
        datas = [('vendor/macos-arm64/lib/libusb-1.0.dylib', 'libusb-1.0.0.dylib', 'SYMLINK'),
                 ('lib/libusb-1.0.dylib', '/usr/local/lib/libusb-1.0.0.dylib', 'SYMLINK'),
                 ('lib/libusb-0.1.dylib', 'libusb-9.dylib', 'SYMLINK'),
                 ('other.txt', str(self.root / 'other.txt'), 'DATA')]
        _, got = self.keep([self.vendor], datas)
        self.assertEqual(got, [datas[0], datas[3]])

    def test_missing_vendor_libusb_refuses(self):
        brew = ('libusb-1.0.dylib', '/usr/local/lib/libusb-1.0.dylib', 'BINARY')
        for entries in ([brew, self.other], [self.other], []):
            with self.subTest(entries=entries):
                with self.assertRaises(SystemExit) as caught:
                    self.keep(entries)
                self.assertIn('REFUSING to build', str(caught.exception))

    def test_vendor_copy_only_at_top_level_refuses(self):
        top = ('libusb-1.0.0.dylib', str(self.file), 'BINARY')
        with self.assertRaises(SystemExit) as caught:
            self.keep([top, self.other])
        self.assertIn(DEST, str(caught.exception))

    def test_prefix_sibling_is_not_vendor(self):
        evil = self.root / 'vendor/macos-arm64/lib-evil'
        evil.mkdir()
        (evil / 'libusb-1.0.0.dylib').write_bytes(b'vendor')
        sib = (DEST, str(evil / 'libusb-1.0.0.dylib'), 'BINARY')
        with self.assertRaises(SystemExit):
            self.keep([sib])

    def test_spec_calls_filter_after_analysis(self):
        spec = (ROOT / 'build/diskos-installer.spec').read_text()
        call = ('a.binaries, a.datas = keep_vendor_libusb(\n'
                '        a.binaries, a.datas, libdir, f"vendor/{TAG}/lib/libusb-1.0.0.dylib",\n    )')
        self.assertIn(call, spec)
        self.assertLess(spec.index('a = Analysis('), spec.index('keep_vendor_libusb(\n'))
        self.assertLess(spec.index(call), spec.index('pyz = PYZ(a.pure)'))


if __name__ == '__main__':
    unittest.main()
