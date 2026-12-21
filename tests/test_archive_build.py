# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
"""Desktop archive build and KDF regression tests."""
import contextlib
import hashlib
import os
from pathlib import Path
import re
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock

from diskos_installer import imagebuild as ib
from diskos_installer.pseudofs import Archive, MARK

SCRATCH = os.environ.get('DISKOS_WIN_SCRATCH')


class KdfTests(unittest.TestCase):
    def test_known_vectors(self):
        vectors = (
            (b'fo123', bytes(range(8)),
             '4599d2baee364f9fb7a5727e340f5fcf07f1910404f8337f'
             '82709d262ee574ca3270193761b8272731c010b563ee3473'),
            (b'', b'\xff' * 8,
             '8ceda4481f9ba9fd002aec93622deee3a312748baa9c6558'
             '20a6524778114fad93a7fe53c8dc71c3d1e372f7842d37a7'),
            (b'x' * 100, b'saltsalt',
             '511a522e167f38185655954a904f2e10d1d94d9a4aa76e6e1b08e13e7e42c8ba'),
        )
        for password, salt, encoded in vectors:
            want = bytes.fromhex(encoded)
            with self.subTest(password=password[:8], dklen=len(want)):
                self.assertEqual(ib._pbkdf2_sha256(password, salt, 10000, len(want)), want)

class FreedIntermediateTests(unittest.TestCase):
    def test_export_is_the_store(self):
        exported = []

        def run(cmd, msys_paths=(), **kw):
            pf = cmd[cmd.index('-pf') + 1]
            Path(pf).write_bytes(b'/ D 1 755 0 0\nf R 1 644 0 0 3 0 0\n' + MARK + b'abc')
            exported.append(pf)
            return SimpleNamespace(returncode=0, stderr='')
        with tempfile.TemporaryDirectory(dir=SCRATCH) as td, mock.patch.object(ib, '_run', side_effect=run), \
                mock.patch('diskos_installer.pseudofs.shutil.copyfileobj', side_effect=AssertionError('copied')):
            with ib._export_archive('image.sq', 'unsquashfs', td) as archive:
                self.assertEqual(b''.join(archive.chunks(0, 3)), b'abc')
                store = archive._store
            self.assertTrue(store.closed)
            self.assertFalse(os.path.exists(exported[0]))

    def test_export_copies_when_it_cannot_be_reopened_for_writing(self):
        real_open = open

        def run(cmd, msys_paths=(), **kw):
            Path(cmd[cmd.index('-pf') + 1]).write_bytes(b'/ D 1 755 0 0\nf R 1 644 0 0 3 0 0\n' + MARK + b'abc')
            return SimpleNamespace(returncode=0, stderr='')

        def guarded_open(path, mode='r', *args, **kw):
            if mode == 'r+b':
                raise PermissionError(13, 'read-only export')
            return real_open(path, mode, *args, **kw)
        with tempfile.TemporaryDirectory(dir=SCRATCH) as td, mock.patch.object(ib, '_run', side_effect=run), \
                mock.patch('diskos_installer.imagebuild.open', side_effect=guarded_open, create=True):
            with ib._export_archive('image.sq', 'unsquashfs', td) as archive:
                self.assertEqual(b''.join(archive.chunks(0, 3)), b'abc')

    def test_adopted_store_edits_and_failures(self):
        with tempfile.TemporaryDirectory(dir=SCRATCH) as td:
            pf = Path(td, 'x.pf')
            pf.write_bytes(b'/ D 1 755 0 0\nf R 1 644 0 0 3 0 0\n' + MARK + b'abc')
            with Archive.adopt(open(pf, 'r+b')) as archive:
                archive.file(b'g', b'defg')
                with Archive(archive.dump()) as check:
                    self.assertEqual(check.manifest()[b'g'][1][0], 4)
            pf.write_bytes(b'/ D 1 755 0 0\nf R 1 644 0 0 9 0 0\n' + MARK + b'abc')
            store = open(pf, 'r+b')
            with self.assertRaises(ValueError):
                Archive.adopt(store)
            self.assertTrue(store.closed)

    def test_write_checks_in_place(self):
        with Archive(b'/ D 1 755 0 0\nf R 1 644 0 0 3 0 0\n' + MARK + b'abc') as archive:
            archive.file(b'g', b'defg')
            before = archive.dump()
            with mock.patch('diskos_installer.pseudofs.shutil.copyfileobj',
                            side_effect=AssertionError('copied')):
                out = tempfile.TemporaryFile()
                with out:
                    archive.write(out)
                    out.seek(0)
                    self.assertEqual(out.read(), before)
            with mock.patch.object(Archive, '_write', lambda self, o: o.write(b'/ D 1 755 0 0\n' + MARK + b'x')):
                with tempfile.TemporaryFile() as out, self.assertRaises(ValueError):
                    archive.write(out)

    def test_pack_input_freed_before_output_check(self):
        state = {}

        @contextlib.contextmanager
        def export(*args, **kw):
            with Archive(b'/ D 17 755 0 0\n' + MARK) as archive:
                yield archive

        def run(cmd, msys_paths=(), **kw):
            state['pf'] = cmd[cmd.index('-pf') + 1]
            Path(cmd[2]).write_bytes(b'hsqs')
            return SimpleNamespace(returncode=0, stderr='')

        def validate(*args, **kw):
            state['pf_at_check'] = os.path.exists(state['pf'])
        with tempfile.TemporaryDirectory(dir=SCRATCH) as td, contextlib.ExitStack() as stack:
            for target, kw in (('check_archive_squashfs_tools', {}),
                               ('validate_stock_archive', {'return_value': '257'}),
                               ('_validate_ui_elf', {}), ('_export_archive', {'side_effect': export}),
                               ('edit_image', {'return_value': (b'b', 'bb', 'ui', 2)}),
                               ('validate_archive_output', {'side_effect': validate}),
                               ('_run', {'side_effect': run}), ('IMG_SIZE', {'new': 4096})):
                stack.enter_context(mock.patch.object(ib, target, **kw))
            out = os.path.join(td, 'image.bin')
            ib._build_archive_image('stock', 'ui', 'public', out, td, mock.Mock(), None,
                                    'mksquashfs', 'unsquashfs', b'0' * 32 + b'\n')
            self.assertIs(state['pf_at_check'], False)
            self.assertEqual(os.path.getsize(out), 4096)

    def test_pack_input_removal_may_wait_for_cleanup(self):
        # A pack input still held open elsewhere (Windows, no delete sharing) must not fail the build.
        real_unlink = os.unlink
        refused = []

        @contextlib.contextmanager
        def export(*args, **kw):
            with Archive(b'/ D 17 755 0 0\n' + MARK) as archive:
                yield archive

        def run(cmd, msys_paths=(), **kw):
            Path(cmd[2]).write_bytes(b'hsqs')
            return SimpleNamespace(returncode=0, stderr='')

        def unlink(path, *args, **kw):
            if str(path).endswith('edited.pf') and not refused:
                refused.append(path)
                raise PermissionError(13, 'in use')
            return real_unlink(path, *args, **kw)
        with tempfile.TemporaryDirectory(dir=SCRATCH) as td, contextlib.ExitStack() as stack:
            for target, kw in (('check_archive_squashfs_tools', {}),
                               ('validate_stock_archive', {'return_value': '257'}),
                               ('_validate_ui_elf', {}), ('_export_archive', {'side_effect': export}),
                               ('edit_image', {'return_value': (b'b', 'bb', 'ui', 2)}),
                               ('validate_archive_output', {}),
                               ('_run', {'side_effect': run}), ('IMG_SIZE', {'new': 4096})):
                stack.enter_context(mock.patch.object(ib, target, **kw))
            stack.enter_context(mock.patch.object(ib.os, 'unlink', side_effect=unlink))
            out = os.path.join(td, 'image.bin')
            ib._build_archive_image('stock', 'ui', 'public', out, td, mock.Mock(), None,
                                    'mksquashfs', 'unsquashfs', b'0' * 32 + b'\n')
            self.assertEqual(len(refused), 1)
            self.assertEqual(os.path.getsize(out), 4096)
            self.assertEqual(os.listdir(td), ['image.bin'])

    def test_streamed_md5_reported(self):
        rep = mock.Mock()

        @contextlib.contextmanager
        def export(*args, **kw):
            with Archive(b'/ D 17 755 0 0\n' + MARK) as archive:
                yield archive

        def run(cmd, msys_paths=(), **kw):
            Path(cmd[2]).write_bytes(b'hsqs' + bytes(range(256)) * 5000)
            return SimpleNamespace(returncode=0, stderr='')
        with tempfile.TemporaryDirectory(dir=SCRATCH) as td, contextlib.ExitStack() as stack:
            for target, kw in (('check_archive_squashfs_tools', {}),
                               ('validate_stock_archive', {'return_value': '257'}),
                               ('_validate_ui_elf', {}), ('_export_archive', {'side_effect': export}),
                               ('edit_image', {'return_value': (b'b', 'bb', 'ui', 2)}),
                               ('validate_archive_output', {}),
                               ('_run', {'side_effect': run}), ('IMG_SIZE', {'new': 3 << 20})):
                stack.enter_context(mock.patch.object(ib, target, **kw))
            out = os.path.join(td, 'image.bin')
            ib._build_archive_image('stock', 'ui', 'public', out, td, rep, None,
                                    'mksquashfs', 'unsquashfs', b'0' * 32 + b'\n')
            want = hashlib.md5(Path(out).read_bytes()).hexdigest()
        self.assertTrue(re.search(r'md5=' + want + r'\Z', rep.ok.call_args.args[0]))


if __name__ == '__main__':
    unittest.main()
