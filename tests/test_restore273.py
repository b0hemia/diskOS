# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
"""V2.73 restore-stock: the stock rootfs comes from the signed OTA set (never a ZIP), and the recovery-page
reference may be FiiO's V2.57 ZIP because recovery 18 is identical. Network, flasher and image gate are mocked."""
import hashlib
import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import test_recovery_pages as trp
from diskos_installer import basegate, firmware_resolve as fr, flasher, imagebuild, otaset, service, state


class RestoreFlow(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        env = mock.patch.dict(os.environ, {'DISKOS_INSTALLER_HOME': os.path.join(self.tmp.name, 'home')})
        env.start()
        self.addCleanup(env.stop)
        self.rep = mock.Mock()
        self.calls = {}

    def run_restore(self, params, mver='273', backup=False, backup_ver='273', flash_side=None):
        def stock_rootfs(set_dir, out, work, rep=None):
            Path(out).write_bytes(b'hsqs' + bytes(100))

        def flash_or_confirm(image, m, pending, log, rep, confirm, zip_, operation, summary):
            self.calls['flash'] = (image, m, zip_)
            if flash_side:
                raise flash_side
            return {}, []
        patches = [mock.patch.object(otaset, 'fetch', return_value='/set'),
                   mock.patch.object(otaset, 'stock_rootfs', side_effect=stock_rootfs),
                   mock.patch.object(imagebuild, 'validate_stock_rootfs', return_value=mver),
                   mock.patch.object(imagebuild, 'extract_stock_rootfs',
                                     side_effect=lambda fw, out, work, rep=None: Path(out).write_bytes(b'hsqs')),
                   mock.patch.object(service, 'require_firmware_dependencies'),
                   mock.patch.object(service, '_stage_stock', return_value='g1'),
                   mock.patch.object(state, 'generation_paths', return_value=('/g1/stock.bin', '')),
                   mock.patch.object(flasher, 'preflight'),
                   mock.patch.object(service, '_flash_or_confirm', side_effect=flash_or_confirm),
                   mock.patch.object(otaset, 'stock_rootfs_from_zip', create=True,
                                     side_effect=lambda z, out, work, rep=None: stock_rootfs(None, out, work)),
                   mock.patch.object(service, '_zip273', create=True, side_effect=lambda p: p.get('firmware') == 'v273.zip')]
        if backup:
            patches += [mock.patch.object(state, 'have_stock_image', return_value=True),
                        mock.patch.object(state, 'pointer_status', return_value=('ok', '')),
                        mock.patch.object(state, 'stock_paths', return_value=('/saved/stock.bin', '')),
                        mock.patch.object(service, '_ensure_full_size', side_effect=lambda p, rep: p),
                        mock.patch.object(state, 'current_generation', return_value='g0'),
                        mock.patch.object(state, 'read_manifest',
                                          return_value=None if backup_ver is None else
                                          {} if backup_ver == 'norecord' else {'main_os_ver': backup_ver})]
        started = [p.start() for p in patches]
        for p in patches:
            self.addCleanup(p.stop)
        self.mocks = dict(zip(('fetch', 'stock_rootfs', 'validate', 'extract', 'deps', 'stage', 'paths', 'preflight',
                               'flash', 'from_zip'), started))
        return service.do_restore(params, self.rep, lambda summary: True)

    def test_273_without_backup_fetches_the_ota_set(self):
        r = self.run_restore({'base': '273'})
        self.assertTrue(r['ok'])
        self.mocks['fetch'].assert_called_once()
        self.mocks['stock_rootfs'].assert_called_once()
        self.assertEqual(self.mocks['stage'].call_args.args[1], '273')
        self.assertEqual(self.calls['flash'][:2], ('/g1/stock.bin', '273'))
        self.mocks['extract'].assert_not_called()

    def test_273_with_the_v273_zip_rebuilds_from_it_and_it_is_the_recovery_reference(self):
        for params in ({'firmware': 'v273.zip'}, {'firmware': 'v273.zip', 'base': '273'}):
            for backup in (False, True):
                with self.subTest(params=params, backup=backup):
                    self.calls.clear()
                    r = self.run_restore(dict(params), backup=backup)
                    self.assertTrue(r['ok'])
                    self.mocks['from_zip'].assert_called()
                    self.assertEqual(self.mocks['from_zip'].call_args.args[0], 'v273.zip')
                    self.mocks['fetch'].assert_not_called()
                    self.mocks['extract'].assert_not_called()
                    self.assertEqual(self.mocks['stage'].call_args.args[1], '273')
                    self.assertEqual(self.calls['flash'][:3], ('/g1/stock.bin', '273', 'v273.zip'))

    def test_the_v273_zip_never_goes_with_another_explicit_base(self):
        with self.assertRaises(imagebuild.BuildError) as cm:
            self.run_restore({'firmware': 'v273.zip', 'base': '257'})
        self.assertEqual(cm.exception.code, 'E270')
        self.mocks['from_zip'].assert_not_called()
        self.mocks['stage'].assert_not_called()

    def test_273_refuses_a_zip_or_a_stock_file(self):
        for key in ('firmware', 'stock'):
            with self.subTest(key=key):
                with self.assertRaises(imagebuild.BuildError) as cm:
                    self.run_restore({'base': '273', key: 'x'})
                self.assertEqual(cm.exception.code, 'E270')
        self.mocks['fetch'].assert_not_called()

    def test_273_with_a_saved_backup_needs_no_download(self):
        r = self.run_restore({'base': '273'}, backup=True)
        self.assertTrue(r['ok'])
        self.mocks['fetch'].assert_not_called()
        self.assertEqual(self.calls['flash'][0], '/saved/stock.bin')

    def test_273_with_an_older_saved_backup_fetches_the_ota_set(self):
        # installed on V2.57, then FiiO's own V2.73 update: the saved V2.57 (or legacy, unrecorded) backup cannot restore a V2.73 Disc
        for ver in ('257', None):
            with self.subTest(backup_ver=ver):
                r = self.run_restore({'base': '273'}, backup=True, backup_ver=ver)
                self.assertTrue(r['ok'])
                self.mocks['fetch'].assert_called_once()
                self.assertEqual(self.calls['flash'][:2], ('/g1/stock.bin', '273'))

    def test_an_unrecorded_273_backup_without_a_base_never_reaches_staging_or_flash(self):
        # no manifest at all, and a manifest without main_os_ver ('norecord'): neither is a V2.73 record
        for backup_ver in (None, 'norecord'):
            with self.subTest(backup_ver=backup_ver):
                self.calls.clear()
                with self.assertRaises(imagebuild.BuildError) as cm:
                    self.run_restore({}, mver='273', backup=True, backup_ver=backup_ver)
                self.assertEqual(cm.exception.code, 'E270')
                self.mocks['stage'].assert_not_called()
                self.assertNotIn('flash', self.calls)

    def test_a_recorded_273_backup_without_a_base_still_restores(self):
        r = self.run_restore({}, mver='273', backup=True, backup_ver='273')
        self.assertTrue(r['ok'])
        self.mocks['stage'].assert_not_called()
        self.assertEqual(self.calls['flash'][:2], ('/saved/stock.bin', '273'))

    def test_an_older_unrecorded_backup_still_takes_the_legacy_resave(self):
        r = self.run_restore({}, mver='257', backup=True, backup_ver=None)
        self.assertTrue(r['ok'])
        self.mocks['stage'].assert_called_once()
        self.assertEqual(self.mocks['stage'].call_args.args[1], '257')
        self.assertEqual(self.calls['flash'][:2], ('/g1/stock.bin', '257'))

    def test_273_recovery_zip_is_the_reference_zip(self):
        self.run_restore({'base': '273', 'recovery_zip': 'v257.zip'})
        self.assertEqual(self.calls['flash'][2], 'v257.zip')

    def test_a_zip_that_yields_273_is_refused_even_without_a_base(self):
        # restore --firmware: V2.73 bytes only from the signed OTA set; the override never relaxes it
        for env in ({}, {'DISKOS_ALLOW_UNTESTED_FW': '1'}):
            for params in ({'firmware': 'fw.zip'}, {'firmware': 'fw.zip', 'base': '257'}):
                with self.subTest(env=env, params=params), mock.patch.dict(os.environ, env):
                    with self.assertRaises(imagebuild.BuildError) as cm:
                        self.run_restore(params, mver='273')
                    self.assertEqual(cm.exception.code, 'E270')
                    self.mocks['stage'].assert_not_called()
                    self.assertNotIn('flash', self.calls)

    def test_the_restore_override_never_relaxes_a_273_image(self):
        with tempfile.TemporaryDirectory() as td:
            img = os.path.join(td, 's.sq')
            Path(img).write_bytes(b'hsqs' + bytes(100))
            with mock.patch.dict(os.environ, {'DISKOS_ALLOW_UNTESTED_FW': '1'}):
                with self.assertRaises(imagebuild.BuildError) as cm:
                    imagebuild._validate_stock_version(img, 'SNOWSKY_DISC', '273', mock.Mock(), True)
                self.assertEqual(cm.exception.code, 'E224')
                self.assertNotIn('DISKOS_ALLOW_UNTESTED_FW', str(cm.exception))
                # older versions keep the override
                imagebuild._validate_stock_version(img, 'SNOWSKY_DISC', '257', mock.Mock(), True)

    def test_older_backup_on_a_273_disc_offers_download_or_the_273_zip(self):
        verdict = {'matched_base': '273', 'result': 0xDEAD0008}
        err = flasher.BaseRefused('x', verdict, raw=b'')
        with self.assertRaises(flasher.BaseRefused) as cm:
            self.run_restore({}, mver='257', backup=True, backup_ver='257', flash_side=err)
        msg = str(cm.exception)
        self.assertIn("Choose V2.73 and download FiiO's update", msg)
        self.assertIn("official V2.73 ZIP (--firmware <zip>)", msg)

    def test_other_bases_refusal_text_is_unchanged(self):
        err = flasher.BaseRefused('x', {'matched_base': '240', 'result': 0xDEAD0008}, raw=b'')
        with self.assertRaises(flasher.BaseRefused) as cm:
            self.run_restore({}, mver='257', backup=True, backup_ver='257', flash_side=err)
        self.assertIn('restore-stock --firmware <zip>', str(cm.exception))

    def test_other_bases_still_restore_from_a_zip(self):
        r = self.run_restore({'firmware': 'fw.zip'}, mver='257')
        self.assertTrue(r['ok'])
        self.mocks['extract'].assert_called_once()
        self.mocks['fetch'].assert_not_called()
        self.assertEqual(self.calls['flash'], ('/g1/stock.bin', '257', 'fw.zip'))


class RecoveryReference273(trp.Workdir):
    make_zip = trp.RecoveryReference.make_zip

    def setUp(self):
        super().setUp()
        entry = dict(basegate.CATALOGUE['273'], recovery_rootfs=trp.SIM['recovery_rootfs'])
        p = mock.patch.dict(basegate.CATALOGUE, {'273': entry})
        p.start()
        self.addCleanup(p.stop)

    @unittest.skipUnless(trp._crypto(), 'pycryptodome is not installed')
    def test_a_matching_recovery_chain_is_accepted_for_273(self):
        out = self.dir / 'out'
        imagebuild.extract_recovery_rootfs(str(self.make_zip(trp.REF)), '273', str(out))
        self.assertEqual(out.read_bytes(), trp.REF)

    @unittest.skipUnless(trp._crypto(), 'pycryptodome is not installed')
    def test_a_different_recovery_chain_is_refused_for_273(self):
        other = bytes(reversed(trp.REF))
        out = self.dir / 'out'
        with self.assertRaises(imagebuild.BuildError) as cm:
            imagebuild.extract_recovery_rootfs(str(self.make_zip(other)), '273', str(out))
        self.assertEqual(cm.exception.code, 'E215')
        self.assertFalse(out.exists())

    def test_the_refusal_names_the_v257_zip(self):
        first = mock.Mock(verdict={}, raw=b'', message='m')
        for recheck in (False, True):
            confirm = mock.Mock()
            confirm.recheck_recovery_pages = recheck
            with self.subTest(recheck=recheck):
                with mock.patch.object(basegate, 'survey_offer', return_value=(None, 'no reference recovery rootfs')):
                    with self.assertRaises(flasher.BaseRefused) as cm:
                        service._prepare_recovery_retry(first, str(self.image), '273', 'log', mock.Mock(), confirm,
                                                        None, 'restoring', {}, None)
                self.assertIn('V2.57', str(cm.exception))
                self.assertNotIn('V2.73 firmware zip', str(cm.exception))
                self.assertEqual(cm.exception.required_firmware, '257' if recheck else None)


class PlanRestoreWithoutBase(unittest.TestCase):
    def plan(self, manifest, mver='273'):
        with mock.patch.object(fr, '_backup_problem', return_value=(mver, '/saved/stock.bin', None)), \
                mock.patch.object(state, 'current_generation', return_value='g0'), \
                mock.patch.object(state, 'read_manifest', return_value=manifest):
            return fr.plan_restore(None)

    def test_an_unrecorded_273_backup_is_never_planned_for_reuse(self):
        for m in (None, {}, {'main_os_ver': '257'}):
            with self.subTest(manifest=m):
                with self.assertRaises(fr.FirmwareResolveError):
                    self.plan(m)

    def test_a_recorded_273_backup_is_planned_for_reuse(self):
        self.assertEqual(self.plan({'main_os_ver': '273'}).action, 'backup')

    def test_an_older_unrecorded_backup_is_still_reused(self):
        self.assertEqual(self.plan(None, mver='257').action, 'backup')


class RecoveryZipRefusal(trp.Workdir):
    def refused(self, zip_path):
        first = mock.Mock(verdict={'result': 0xDEAD0008}, raw=b'', message='m')
        with mock.patch.object(imagebuild, 'extract_recovery_rootfs') as extract:
            with self.assertRaises(flasher.BaseRefused) as cm:
                service._prepare_recovery_retry(first, str(self.image), '273', 'log', mock.Mock(), mock.Mock(),
                                                str(zip_path), 'restoring', {}, None)
        extract.assert_not_called()
        return cm.exception

    def test_a_wrong_version_zip_is_refused(self):
        z = self.dir / 'wrong.zip'
        z.write_bytes(b'PK')
        with mock.patch.object(fr, 'identify_zip', side_effect=fr.WrongVersion('That file is V2.40')):
            e = self.refused(z)
        self.assertIn('no verified reference recovery rootfs', e.no_offer_reason)
        self.assertIn('V2.40', e.no_offer_reason)

    def test_a_corrupt_zip_is_refused(self):
        z = self.dir / 'corrupt.zip'
        z.write_bytes(b'not a zip at all')
        e = self.refused(z)
        self.assertIn('no verified reference recovery rootfs', e.no_offer_reason)


if __name__ == '__main__':
    unittest.main()
