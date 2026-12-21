# SPDX-License-Identifier: GPL-3.0-or-later
"""Release check: no bundled macOS Mach-O may need a newer macOS than MACOS_MINIMUM (issue 64)."""
import io
from pathlib import Path
import struct
import sys
import tarfile
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'build'))
import check_macos_minos as cm  # noqa: E402


def version(major, minor=0, patch=0):
    return (major << 16) | (minor << 8) | patch


def thin(minos=None, legacy=None, platform=1, cpu=0x0100000c, imported=None):
    """A minimal arm64 MH_EXECUTE with LC_BUILD_VERSION and/or LC_VERSION_MIN_MACOSX."""
    cmds = b''
    if minos is not None:
        cmds += struct.pack('<IIIIII', cm.LC_BUILD_VERSION, 24, platform, minos, version(27), 0)
    if legacy is not None:
        cmds += struct.pack('<IIII', cm.LC_VERSION_MIN_MACOSX, 16, legacy, version(27))
    ncmds = (minos is not None) + (legacy is not None)
    tail = b'\0' * 64
    if imported is not None:
        offset = 32 + len(cmds) + 24
        strings = b'\0' + imported + b'\0'
        cmds += struct.pack('<6I', cm.LC_SYMTAB, 24, offset, 1, offset + 16, len(strings))
        tail = struct.pack('<IBBHQ', 1, 1, 0, 0x500, 0) + strings
        ncmds += 1
    header = struct.pack('<IiiIIIII', cm.MH_MAGIC_64, cpu, 0, 2, ncmds, len(cmds), 0, 0)
    return header + cmds + tail


def fat(*slices, fat64=False):
    offset, table, body = 4096, b'', b''
    for cpu, data in slices:
        fields = (cpu, 0, offset + len(body), len(data), 12)
        if fat64:
            table += struct.pack('>iiQQII', *fields, 0)
        else:
            table += struct.pack('>iiIII', *fields)
        body += data + b'\0' * (-len(data) % 4096)
    head = struct.pack('>II', cm.FAT_MAGIC_64 if fat64 else cm.FAT_MAGIC, len(slices)) + table
    return head + b'\0' * (offset - len(head)) + body


class MinosTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='minos ')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def write(self, name, data):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return path

    def run_check(self, *paths, maximum='11.0'):
        out = io.StringIO()
        rc = cm.check([str(p) for p in paths], cm.parse_version(maximum), out)
        return rc, out.getvalue()

    def test_default_minimum_is_eleven(self):
        self.assertEqual(cm.MACOS_MINIMUM, '11.0')

    def test_at_or_below_minimum_passes(self):
        self.write('vendor/usbboot', thin(version(11)))
        self.write('vendor/lib/libusb-1.0.0.dylib', thin(version(10, 15)))
        self.write('vendor/notes.txt', b'not a binary')
        rc, text = self.run_check(self.root / 'vendor')
        self.assertEqual(rc, 0, text)
        self.assertIn('2 Mach-O slice(s) checked, 0 problem(s)', text)

    def test_newer_minimum_fails_and_names_file(self):
        # The shipped 1.2.3 failure: Homebrew bottles built on macOS 27.
        self.write('vendor/usbboot', thin(version(11)))
        bad = self.write('vendor/lib/libusb-1.0.0.dylib', thin(version(27)))
        rc, text = self.run_check(self.root / 'vendor')
        self.assertEqual(rc, 1)
        self.assertIn(str(bad) + ': needs macOS 27.0.0, allowed 11.0.0', text)

    def test_patch_level_counts(self):
        self.write('a', thin(version(11, 0, 1)))
        self.assertEqual(self.run_check(self.root / 'a')[0], 1)

    def test_legacy_version_min_command_is_read(self):
        self.write('old', thin(legacy=version(13)))
        rc, text = self.run_check(self.root / 'old')
        self.assertEqual(rc, 1)
        self.assertIn('needs macOS 13.0.0', text)

    def test_missing_version_command_fails(self):
        self.write('bare', thin())
        rc, text = self.run_check(self.root / 'bare')
        self.assertEqual(rc, 1)
        self.assertIn('no macOS minimum-version load command', text)

    def test_non_macos_platform_is_not_a_macos_minimum(self):
        self.write('ios', thin(version(9), platform=2))
        self.assertEqual(self.run_check(self.root / 'ios')[0], 1)

    def test_every_fat_slice_is_checked(self):
        for fat64 in (False, True):
            with self.subTest(fat64=fat64):
                arm = (0x0100000c, thin(version(11)))
                intel = (0x01000007, thin(version(14), cpu=0x01000007))
                path = self.write('uni', fat(arm, intel, fat64=fat64))
                rc, text = self.run_check(path)
                self.assertEqual(rc, 1)
                self.assertIn('[cpu=0x1000007]: needs macOS 14.0.0', text)

    def test_invalid_macho_is_not_hidden_by_valid_neighbor(self):
        good = thin(version(11))
        self.write('good', good)
        short_slice = bytearray(fat((0x0100000c, good)))
        struct.pack_into('>I', short_slice, 20, 32)
        short_command = bytearray(good)
        struct.pack_into('<I', short_command, 36, 16)
        for broken in (good[:4], short_slice, short_command, fat((0x0100000c, b'junk'))):
            with self.subTest(size=len(broken)):
                self.write('broken', broken)
                rc, text = self.run_check(self.root)
                self.assertEqual(rc, 1)
                self.assertIn('unreadable Mach-O', text)

    def test_known_import_fails_even_with_correct_minos(self):
        for symbol in (b'_pipe2', b'_dup3'):
            with self.subTest(symbol=symbol):
                image = self.write('libusb.dylib', thin(version(11), imported=symbol))
                rc, text = self.run_check(image)
                self.assertEqual(rc, 1)
                self.assertIn('imports ' + symbol.decode(), text)
                self.assertEqual(self.run_check(image, maximum='27.0')[0], 0)

    def test_tar_gz_release_archive_is_scanned(self):
        archive = self.root / 'diskos-installer-macos-arm64.tar.gz'
        with tarfile.open(archive, 'w:gz') as tar:
            for name, data in (('app/Contents/MacOS/diskos-installer', thin(version(11))),
                               ('app/Contents/Frameworks/libzstd.1.5.7.dylib', thin(version(27)))):
                info = tarfile.TarInfo(name)
                info.size = len(data)
                tar.addfile(info, io.BytesIO(data))
        rc, text = self.run_check(archive)
        self.assertEqual(rc, 1)
        self.assertIn('!app/Contents/Frameworks/libzstd.1.5.7.dylib: needs macOS 27.0.0', text)

    def test_symlinks_are_not_double_counted(self):
        real = self.write('lib/liblz4.1.10.0.dylib', thin(version(11)))
        (self.root / 'lib/liblz4.dylib').symlink_to(real.name)
        self.assertIn('1 Mach-O slice(s)', self.run_check(self.root / 'lib')[1])

    def test_external_symlink_fails(self):
        outside = self.write('new.dylib', thin(version(27)))
        self.write('app/good', thin(version(11)))
        (self.root / 'app/new.dylib').symlink_to('../' + outside.name)
        self.assertEqual(cm.main([str(self.root / 'app')]), 2)

    def test_external_archive_symlink_fails(self):
        archive = self.root / 'release.tar.gz'
        with tarfile.open(archive, 'w:gz') as tar:
            good = thin(version(11))
            info = tarfile.TarInfo('good')
            info.size = len(good)
            tar.addfile(info, io.BytesIO(good))
            link = tarfile.TarInfo('app/new.dylib')
            link.type = tarfile.SYMTYPE
            link.linkname = '../../new.dylib'
            tar.addfile(link)
        self.assertEqual(cm.main([str(archive)]), 2)

    def test_empty_scan_never_passes(self):
        self.write('readme.txt', b'hello')
        rc, text = self.run_check(self.root)
        self.assertEqual(rc, 1)
        self.assertIn('no Mach-O files found', text)

    def test_truncated_macho_fails(self):
        self.write('cut', thin(version(11))[:40])
        rc, text = self.run_check(self.root / 'cut')
        self.assertEqual(rc, 1)
        self.assertIn('unreadable Mach-O', text)

    def test_missing_path_is_usage_error(self):
        self.assertEqual(cm.main([str(self.root / 'nope')]), 2)


if __name__ == '__main__':
    unittest.main()
