# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
"""Stock V2.73 as a supported install base. Offline: the OTA fetch is mocked, nothing is built or flashed.

Two images: V2.57-and-older Discs keep today's ZIP/stock path; only a Disc on V2.73 takes its stock rootfs from the
signed OTA set (otaset); its boot hook is wired in the image build (tests/test_wire273.py).
"""
import contextlib
import os
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import test_recovery_pages as trp
from diskos_installer import basegate, firmware_catalogue, imagebuild, otaset, service, state
from diskos_installer.errors import BuildError

KERNEL_273 = (4423744, '74c021b70d2f13c15fb0b66f98fef0e26de49b179466fb448b0a21387a6c8153')
FINGERPRINT = '4c26f12f486b153967efb03dd1a7abc38f394dedb58ba98f1bb1c64cb443e3e3'
OLD_FINGERPRINT = 'd67261bf3f43f562a7ce9c983ee56066f3d37db8288a15f1541b9c56f2d5d3df'


class Rep:
    def __getattr__(self, name):
        return lambda *a, **k: None


class GateEntryTests(unittest.TestCase):
    def test_entry(self):
        e = basegate.CATALOGUE['273']
        self.assertEqual(e['main_kernel'], KERNEL_273)
        self.assertEqual(e['id'], 'v273-r18')
        self.assertLessEqual(len(e['id']), 16)
        self.assertTrue(e['name'].startswith('V2.73 '))

    def test_recovery_is_the_v257_recovery(self):
        for part in ('recovery_kernel', 'recovery_rootfs'):
            self.assertEqual(basegate.CATALOGUE['273'][part], basegate.CATALOGUE['257'][part])

    def test_older_entries_unchanged_and_fingerprint_moved(self):
        self.assertEqual(basegate.CATALOGUE['257']['main_kernel'][1][:8], '1a9484ef')
        self.assertEqual(basegate.catalogue_fingerprint().hex(), FINGERPRINT)
        self.assertNotEqual(FINGERPRINT, OLD_FINGERPRINT)

    def test_policy_sets(self):
        self.assertIn('273', imagebuild.TESTED_FW)
        self.assertIn('273', imagebuild.INSTALL_FW)
        imagebuild.require_installable('273')

    def test_catalogue_consistent_with_an_ota_set_source(self):
        firmware_catalogue.check_consistency()
        self.assertIn('273', firmware_catalogue.CATALOGUE)             # FiiO's V2.73 ZIP is a known official file...
        self.assertEqual(set(firmware_catalogue.OTA_SET_VERSIONS), {'273'})
        self.assertFalse(firmware_catalogue.downloadable('273'))       # ...but "Get firmware" stays the OTA set
        with self.assertRaises(FileNotFoundError):
            firmware_catalogue.verify('/nonexistent', '273')

    def test_drift_is_still_caught(self):
        with mock.patch.object(firmware_catalogue, 'OTA_SET_VERSIONS', frozenset()):
            with self.assertRaisesRegex(RuntimeError, 'catalogue.*drift'):
                firmware_catalogue.check_consistency()


class InstallFlowTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = tmp.name
        env = mock.patch.dict(os.environ, DISKOS_INSTALLER_HOME=os.path.join(self.root, 'state'))
        env.start()
        self.addCleanup(env.stop)
        self.ui = os.path.join(self.root, 'mq_ui')
        with open(self.ui, 'wb') as f:
            f.write(b'x')
        self.zip = os.path.join(self.root, 'fw.zip')
        with open(self.zip, 'wb') as f:
            f.write(b'zip')
        self.calls = []

    def run_install(self, mver, **params):
        calls = self.calls

        def fetch(set_dir, **kw):
            calls.append(('fetch', set_dir))
            return set_dir

        def stock_rootfs(set_dir, out, workdir, rep=None):
            calls.append(('stock_rootfs', set_dir))
            with open(out, 'wb') as f:
                f.write(b'ota-rootfs')
            return '273'

        def extract(fw, out, workdir, rep=None):
            calls.append(('extract', fw))
            with open(out, 'wb') as f:
                f.write(b'zip-rootfs')

        class Stop(Exception):
            pass

        def build(*a, **k):
            calls.append(('build', Path(a[0]).read_bytes()))
            raise Stop()

        base = dict(ui_binary=self.ui, no_ota=True)
        base.update(params)
        with mock.patch.object(otaset, 'fetch', side_effect=fetch), \
                mock.patch.object(otaset, 'stock_rootfs', side_effect=stock_rootfs), \
                mock.patch.object(imagebuild, 'extract_stock_rootfs', side_effect=extract), \
                mock.patch.object(imagebuild, 'validate_stock_rootfs', return_value=mver), \
                mock.patch.object(imagebuild, 'build_image', side_effect=build), \
                mock.patch.object(service, 'require_firmware_dependencies'):
            try:
                service.do_install(base, Rep(), lambda s: False)
            except Stop:
                pass

    def test_273_takes_the_ota_set(self):
        self.run_install('273', base='273')
        kinds = [c[0] for c in self.calls]
        self.assertEqual(kinds, ['fetch', 'stock_rootfs', 'build'])
        self.assertEqual(self.calls[2][1], b'ota-rootfs')
        self.assertTrue(self.calls[0][1].startswith(state.state_dir()))   # the user's cache dir
        self.assertEqual(self.calls[0][1], self.calls[1][1])

    def test_273_refuses_a_user_zip(self):
        with self.assertRaises(BuildError) as cm:
            self.run_install('273', base='273', firmware=self.zip)
        self.assertEqual(cm.exception.code, 'E270')
        self.assertEqual(self.calls, [])

    def test_273_refuses_a_user_stock_image(self):
        with self.assertRaises(BuildError) as cm:
            self.run_install('273', base='273', stock=self.zip)
        self.assertEqual(cm.exception.code, 'E270')
        self.assertEqual(self.calls, [])

    def test_a_zip_that_claims_273_is_refused(self):
        with self.assertRaises(BuildError) as cm:
            self.run_install('273', firmware=self.zip)
        self.assertEqual(cm.exception.code, 'E270')
        self.assertEqual([c[0] for c in self.calls], ['extract'])
        with self.assertRaises(BuildError) as cm:
            self.run_install('273', stock=self.zip)
        self.assertEqual(cm.exception.code, 'E270')

    def test_the_override_does_not_let_a_273_source_through(self):
        with mock.patch.dict(os.environ, {'DISKOS_ALLOW_UNTESTED_FW': '1'}):
            for kind in ('firmware', 'stock'):
                for base in (None, '273', '257'):
                    self.calls.clear()
                    with self.subTest(kind=kind, base=base):
                        extra = {'base': base} if base else {}
                        with self.assertRaises(BuildError) as cm:
                            self.run_install('273', **extra, **{kind: self.zip})
                        self.assertEqual(cm.exception.code, 'E270')
                        self.assertNotIn('build', [c[0] for c in self.calls])

    def test_other_bases_are_unchanged(self):
        for base in (None, '257'):                # an explicit base that disagrees with the image is refused (E270)
            for kind in ('firmware', 'stock'):
                self.calls.clear()
                with self.subTest(base=base, kind=kind):
                    extra = {'base': base} if base else {}
                    self.run_install('257', **extra, **{kind: self.zip})
                    self.assertNotIn('fetch', [c[0] for c in self.calls])
                    self.assertNotIn('stock_rootfs', [c[0] for c in self.calls])
                    self.assertEqual(self.calls[-1][0], 'build')

    def test_base_273_but_other_rootfs_is_refused(self):
        with self.assertRaises(BuildError):
            self.run_install('257', base='273')


class PlanKernelDigestTests(unittest.TestCase):
    """Only compare kernel digests (flash/my_write6.c:522-525). The small image is just plan input."""

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.image = os.path.join(tmp.name, 'image.bin')
        Path(self.image).write_bytes(b'hsqs' + bytes(4092))
        self.ref = os.path.join(tmp.name, 'ref.sq')
        Path(self.ref).write_bytes(trp.REF)
        self.cat = {v: dict(basegate.CATALOGUE[v], recovery_rootfs=trp.SIM['recovery_rootfs']) for v in ('257', '273')}
        p = mock.patch.dict(basegate.CATALOGUE, self.cat)
        p.start()
        self.addCleanup(p.stop)

    def kernel_digests(self, ver):
        return tuple(self.cat[ver][key][1] for key in ('main_kernel', 'recovery_kernel'))

    @staticmethod
    def matches(blob, digests):
        words = struct.unpack('<%dI' % (len(blob) // 4), blob)
        return all(words[start:start + 8] == struct.unpack('>8I', bytes.fromhex(digest))
                   for start, digest in zip((9, 18), digests))

    def plans(self, ver):
        yield 'plain', basegate.build_plan(ver, self.image)
        yield 'confirmed', basegate.build_plan(ver, self.image, excluded=[5, 9], recovery_rootfs_path=self.ref)

    def test_cross_version_and_unknown_kernel_digests_mismatch(self):
        main = self.kernel_digests('257')[0]
        recovery = self.kernel_digests('273')[1]
        for ver, digests in (('273', self.kernel_digests('257')), ('257', self.kernel_digests('273')),
                             ('273', ('0' * 64, recovery)), ('257', (main, '1' * 64))):
            for kind, blob in self.plans(ver):
                with self.subTest(plan=ver, kind=kind, digests=digests):
                    self.assertFalse(self.matches(blob, digests))

    def test_both_kernel_digests_match_the_catalogue(self):
        for ver in ('257', '273'):
            for kind, blob in self.plans(ver):
                with self.subTest(ver=ver, kind=kind):
                    self.assertTrue(self.matches(blob, self.kernel_digests(ver)))

    def test_the_two_kernels_differ(self):
        self.assertNotEqual(basegate.CATALOGUE['257']['main_kernel'], basegate.CATALOGUE['273']['main_kernel'])


class HookRefusalTests(unittest.TestCase):
    """The refusal mechanism stays for future bases; V2.73 itself is supported since the hook is wired."""

    def test_helper(self):
        imagebuild.require_hook_support('257')
        imagebuild.require_hook_support('273')
        with mock.patch.object(imagebuild, 'HOOK_UNSUPPORTED', {'999'}):
            with self.assertRaises(BuildError) as cm:
                imagebuild.require_hook_support('999')
        self.assertEqual(cm.exception.code, 'E269')
        self.assertIn('boot support not built yet', str(cm.exception))

    def test_archive_path_refuses_with_e269(self):
        with tempfile.TemporaryDirectory() as td:
            ui = os.path.join(td, 'ui')
            Path(ui).write_bytes(b'x')
            with mock.patch.object(imagebuild, 'check_archive_squashfs_tools'), \
                    mock.patch.object(imagebuild, 'validate_stock_archive', return_value='999'), \
                    mock.patch.object(imagebuild, 'require_installable'), \
                    mock.patch.object(imagebuild, 'HOOK_UNSUPPORTED', {'999'}), \
                    mock.patch.object(imagebuild, '_validate_ui_elf'), \
                    mock.patch.object(imagebuild, '_export_archive') as export, \
                    mock.patch.object(imagebuild, 'edit_image') as edit:
                with self.assertRaises(BuildError) as cm:
                    imagebuild._build_archive_image('s.zip', ui, 'public', os.path.join(td, 'o.bin'), td, Rep(),
                                                    None, 'mk', 'unsq', None)
            self.assertEqual(cm.exception.code, 'E269')
            export.assert_not_called()
            edit.assert_not_called()

    def test_build_image_refuses_before_the_hook_is_applied(self):
        with tempfile.TemporaryDirectory() as td:
            ui = os.path.join(td, 'ui')
            Path(ui).write_bytes(b'x')
            ok = mock.Mock(returncode=0, stderr='')
            with mock.patch.object(imagebuild.bundle.platform_probe, 'host', return_value=('linux', 'x')), \
                    mock.patch.object(imagebuild, '_squashfs_tools', return_value=('mk', 'unsq')), \
                    mock.patch.object(imagebuild, 'check_squashfs_tools'), \
                    mock.patch.object(imagebuild, '_case_sensitive_extract_root',
                                      lambda workdir, rep: contextlib.nullcontext(workdir)), \
                    mock.patch.object(imagebuild, '_run', return_value=ok), \
                    mock.patch.object(imagebuild, 'validate_stock_rootfs', return_value='999'), \
                    mock.patch.object(imagebuild, 'require_installable'), \
                    mock.patch.object(imagebuild, 'HOOK_UNSUPPORTED', {'999'}), \
                    mock.patch.object(imagebuild, '_validate_ui_elf'), \
                    mock.patch.object(imagebuild, 'edit_image') as edit:
                with self.assertRaises(BuildError) as cm:
                    imagebuild.build_image(os.path.join(td, 's.sq'), ui, 'public', os.path.join(td, 'o.bin'), td,
                                           rep=Rep(), no_ota=True)
            self.assertEqual(cm.exception.code, 'E269')
            edit.assert_not_called()


if __name__ == '__main__':
    unittest.main()
