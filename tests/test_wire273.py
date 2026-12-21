# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
"""V2.73 boot hook wired into the image build: dispatch by the stock script's sha256, base/script agreement,
the SD guard edit, output validation, and byte-identical V2.57-era output. Synthetic stand-ins only; FiiO's real
V2.73 script is read through DISKOS_FW273_INIT and the test is skipped when it is unset."""
import hashlib
import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from diskos_installer import boothook273, bundle, imagebuild as ib
from diskos_installer.buildfs import ArchiveFS, TreeFS
from diskos_installer.pseudofs import Archive, MARK
from test_boothook273 import STAND_IN, STAND_IN_SHA

RAW257 = ib._LAUNCH.encode('utf-8')
# sha256 of the V2.57-era hook output for RAW257, taken from the unchanged pre-wiring function (66f2019).
OUT257_SHA = '4a451ecb138f3d764fa234d71149e1db5a9d6c8d7d471af760fa6389bc4b751f'
BOOT = b'usr/project/fiio_init.sh'
FLASH_ID = b'0123456789abcdef0123456789abcdef\n'


def pin273():
    return mock.patch.object(boothook273, 'KNOWN_FIIO_INIT_273_SHA256', STAND_IN_SHA)


def pin257():
    return mock.patch.object(ib, 'KNOWN_FIIO_INIT_SHA256', {hashlib.sha256(RAW257).hexdigest()})


class Dispatch(unittest.TestCase):
    def test_273_script_gets_the_273_hook(self):
        with pin273():
            out = ib._patched_boot_bytes(STAND_IN, '273')
            self.assertEqual(out, boothook273.patch(STAND_IN))
            self.assertEqual(ib._patched_boot_bytes(STAND_IN), out)
            boothook273.validate(out)
            ib._check_boot_script_output(out, out)

    def test_257_output_is_byte_identical(self):
        with pin257():
            for base in (None, '257', '240'):
                with self.subTest(base=base):
                    self.assertEqual(hashlib.sha256(ib._patched_boot_bytes(RAW257, base)).hexdigest(), OUT257_SHA)
            out = ib._patched_boot_bytes(RAW257, '257')
            ib._check_boot_script_output(out, out)

    def test_base_and_script_must_agree(self):
        with pin273(), pin257():
            for raw, base in ((RAW257, '273'), (STAND_IN, '257'), (STAND_IN, '240')):
                with self.subTest(base=base):
                    with self.assertRaises(ib.BuildError) as cm:
                        ib._patched_boot_bytes(raw, base)
                    self.assertEqual(cm.exception.code, 'E270')

    def test_unknown_script_stays_refused(self):
        with pin273(), pin257():
            with self.assertRaises(ib.BuildError) as cm:
                ib._patched_boot_bytes(b'#!/bin/sh\n')
            self.assertEqual(cm.exception.code, 'E223')

    def test_273_output_check_rejects_tampering(self):
        with pin273():
            out = ib._patched_boot_bytes(STAND_IN, '273')
            for name, bad in (('stock edit', out.replace(b'stop_fiio() {', b'stop_fiio() { :')),
                              ('other bytes', out + b'# x\n')):
                with self.subTest(name):
                    with self.assertRaises(ib.BuildError) as cm:
                        ib._check_boot_script_output(bad, bad)
                    self.assertEqual(cm.exception.code, 'E232')
            with self.assertRaises(ib.BuildError) as cm:
                ib._check_boot_script_output(out, out + b'\n')
            self.assertEqual(cm.exception.code, 'E232')

    def test_hook_unsupported_mechanism_still_refuses(self):
        self.assertNotIn('273', ib.HOOK_UNSUPPORTED)
        ib.require_hook_support('273')
        with mock.patch.object(ib, 'HOOK_UNSUPPORTED', {'999'}):
            with self.assertRaises(ib.BuildError) as cm:
                ib.require_hook_support('999')
            self.assertEqual(cm.exception.code, 'E269')


@unittest.skipIf(os.name == 'nt', 'needs POSIX file modes')
class EditImage273(unittest.TestCase):
    def systems(self):
        tmp = tempfile.TemporaryDirectory(prefix='wire273-')
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name) / 'tree'
        root.mkdir()
        archive = Archive(b'/ D 1 755 0 0\n' + MARK)
        self.addCleanup(archive.close)
        out = [ArchiveFS(archive, clock=1791417600)]
        if hasattr(os, 'link'):
            out.append(TreeFS(root, clock=1791417600))
        for fs in out:
            fs.replace_file(BOOT, STAND_IN, 0o751)
            fs.replace_file(b'etc/init.d/S50avahi-daemon', ib._STOCK_AVAHI, 0o755)
            fs.replace_file(b'bin/busybox', b'busybox', 0o755)
        return out

    def test_273_build_edit_patches_and_guards_rm(self):
        mask = os.umask(0o022)
        self.addCleanup(os.umask, mask)
        for fs in self.systems():
            with self.subTest(fs=type(fs).__name__), pin273():
                patched, bb_sha, _, _ = ib.edit_image(fs, bundle.data('mq_ui'), 'public', None,
                                                      flash_id=FLASH_ID, base_ver='273')
                self.assertEqual(patched, boothook273.patch(STAND_IN))
                self.assertEqual(fs.read_bytes(BOOT), patched)
                # the SD-wipe guard on /bin/rm is applied for this base too
                self.assertNotEqual(fs.read_bytes(b'bin/rm'), b'busybox')
                ib._validate_sd_guards(fs, bb_sha)
                ib._check_boot_script_output(fs.read_bytes(BOOT), patched)

    def test_273_base_with_a_257_script_is_refused_before_any_write(self):
        mask = os.umask(0o022)
        self.addCleanup(os.umask, mask)
        for fs in self.systems():
            with self.subTest(fs=type(fs).__name__), pin273():
                with self.assertRaises(ib.BuildError) as cm:
                    ib.edit_image(fs, bundle.data('mq_ui'), 'public', None, flash_id=FLASH_ID, base_ver='257')
                self.assertEqual(cm.exception.code, 'E270')
                self.assertEqual(fs.read_bytes(BOOT), STAND_IN)


class RealScript(unittest.TestCase):
    @unittest.skipUnless(os.environ.get('DISKOS_FW273_INIT'), 'set DISKOS_FW273_INIT to the V2.73 fiio_init.sh')
    def test_real(self):
        with open(os.environ['DISKOS_FW273_INIT'], 'rb') as f:
            raw = f.read()
        out = ib._patched_boot_bytes(raw, '273')
        self.assertEqual(out, boothook273.patch(raw))
        ib._check_boot_script_output(out, out)
        with self.assertRaises(ib.BuildError) as cm:
            ib._patched_boot_bytes(raw, '257')
        self.assertEqual(cm.exception.code, 'E270')


if __name__ == '__main__':
    unittest.main()
