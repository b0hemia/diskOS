# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
"""CLI/resolver/service routing for a V2.73 Disc: --base 273 uses the signed OTA set, never a ZIP; the V2.57
recovery ZIP is checked and read only on the unreadable-page path. Network, flasher and image gate are mocked."""
import contextlib
import unittest
from unittest import mock

import test_recovery_pages as trp
import test_restore273 as t273
from diskos_installer import __main__ as cli
from diskos_installer import basegate, firmware_resolve as fr, flasher, imagebuild, otaset, service, state


def parse(*argv):
    return cli.build_parser().parse_args(list(argv))


class Parser(unittest.TestCase):
    def test_both_commands_take_base_and_recovery_zip(self):
        for cmd in ('install', 'restore-stock'):
            a = parse(cmd, '--base', '273', '--recovery-zip', 'v257.zip')
            self.assertEqual((a.base, a.recovery_zip), ('273', 'v257.zip'))
            self.assertIsNone(parse(cmd).base)

    def test_an_unknown_base_is_rejected(self):
        with self.assertRaises(SystemExit), mock.patch('sys.stderr'):
            parse('install', '--base', '240')


class Install(unittest.TestCase):
    def run_install(self, *argv):
        with mock.patch.object(cli.service, 'do_install', return_value={'ok': True}) as di, \
                mock.patch.object(cli.flasher, 'flash_eligible', return_value=True), \
                mock.patch.object(cli.ui, 'err'), mock.patch.object(cli.ui, 'info'):
            rc = cli.cmd_install(parse('install', *argv))
        return rc, di

    def test_base_273_needs_no_zip_and_forwards_the_plan(self):
        rc, di = self.run_install('--base', '273', '--recovery-zip', 'v257.zip', '-y')
        self.assertEqual(rc, 0)
        params = di.call_args[0][0]
        self.assertEqual((params['base'], params['recovery_zip']), ('273', 'v257.zip'))
        self.assertFalse(params['firmware'] or params['stock'])

    def test_base_273_refuses_a_rootfs(self):
        rc, di = self.run_install('--base', '273', '--stock', 'x')
        self.assertEqual(rc, 2)
        di.assert_not_called()

    def test_base_273_takes_the_v273_zip_and_forwards_it_without_a_recovery_zip(self):
        for extra in (('--base', '273'), ()):
            with self.subTest(extra=extra):
                rc, di = self.run_install('--firmware', 'v273.zip', *extra, '-y')
                self.assertEqual(rc, 0)
                params = di.call_args[0][0]
                self.assertEqual(params['firmware'], 'v273.zip')
                self.assertEqual(params.get('base'), '273' if extra else None)
                self.assertNotIn('recovery_zip', params)

    def test_a_recovery_zip_is_not_needed_with_the_v273_zip(self):
        rc, di = self.run_install('--base', '273', '--firmware', 'v273.zip', '--recovery-zip', 'r.zip')
        self.assertEqual(rc, 2)
        di.assert_not_called()

    def test_a_recovery_zip_needs_base_273(self):
        rc, di = self.run_install('--firmware', 'x.zip', '--recovery-zip', 'v257.zip')
        self.assertEqual(rc, 2)
        di.assert_not_called()

    def test_base_257_and_the_default_pass_exactly_what_they_did_before(self):
        for extra, base in (((), None), (('--base', '257'), '257')):
            with self.subTest(extra=extra):
                rc, di = self.run_install('--firmware', 'x.zip', *extra)
                want = {'firmware': 'x.zip', 'stock': None, 'ui_binary': None, 'variant': 'public',
                        'ota_rootpub': None, 'no_ota': False}
                if base:
                    want['base'] = base          # an explicit choice is forwarded so the service can enforce it
                self.assertEqual(di.call_args[0][0], want)
        rc, di = self.run_install('--base', '257')
        self.assertEqual(rc, 2)                      # still needs a ZIP or rootfs
        di.assert_not_called()


class Restore(unittest.TestCase):
    def run_restore(self, *argv):
        with mock.patch.object(cli.service, 'do_restore', return_value={'ok': True}) as dr, \
                mock.patch.object(cli.ui, 'err'):
            rc = cli.cmd_restore_stock(parse('restore-stock', *argv))
        return rc, dr

    def test_base_273_routes_to_the_ota_set(self):
        rc, dr = self.run_restore('--base', '273', '--recovery-zip', 'v257.zip')
        self.assertEqual(rc, 0)
        self.assertEqual(dr.call_args[0][0], {'firmware': None, 'base': '273', 'recovery_zip': 'v257.zip'})

    def test_base_273_takes_the_v273_zip(self):
        rc, dr = self.run_restore('--base', '273', '--firmware', 'v273.zip')
        self.assertEqual(rc, 0)
        self.assertEqual(dr.call_args[0][0], {'firmware': 'v273.zip', 'base': '273'})

    def test_the_default_params_are_unchanged(self):
        rc, dr = self.run_restore('--firmware', 'x.zip')
        self.assertEqual(dr.call_args[0][0], {'firmware': 'x.zip'})
        rc, dr = self.run_restore('--base', '257')
        self.assertEqual(dr.call_args[0][0], {'firmware': None, 'base': '257'})
        rc, dr = self.run_restore()
        self.assertEqual(dr.call_args[0][0], {'firmware': None})


class Resolver(unittest.TestCase):
    def test_source_plan(self):
        self.assertEqual(fr.source_plan('273'), fr.SourcePlan('273', 'ota_set', '257'))
        self.assertEqual(fr.source_plan('257', firmware='z'), fr.SourcePlan('257', 'zip'))
        self.assertEqual(fr.source_plan(None, stock='s'), fr.SourcePlan(None, 'stock'))
        self.assertEqual(fr.source_plan(None), fr.SourcePlan(None, 'backup'))
        self.assertEqual(fr.source_plan('273', firmware='z'), fr.SourcePlan('273', 'zip', '273'))
        with self.assertRaises(fr.FirmwareResolveError):
            fr.source_plan('273', stock='s')
        with self.assertRaises(fr.FirmwareResolveError):
            fr.source_plan('273', firmware='z', recovery_zip='r')
        with self.assertRaises(fr.FirmwareResolveError):
            fr.source_plan('257', firmware='z', recovery_zip='r')
        with self.assertRaises(fr.UnknownVersion):
            fr.source_plan('999')

    def test_space_and_restore_plan_know_the_ota_only_version(self):
        self.assertGreater(fr.space_needed('273'), fr.space_needed('257', None) - fr.firmware_catalogue.CATALOGUE['257'].size)
        with mock.patch.object(fr, '_backup_problem', return_value=(None, None, 'no saved stock backup')):
            plan = fr.plan_restore('273')
        self.assertEqual((plan.action, plan.version), ('firmware', '273'))
        with self.assertRaises(fr.UnknownVersion):
            fr.resolve_firmware('273')               # the ZIP catalogue is never indexed with 273


class Refusal(unittest.TestCase):
    def test_a_257_273_mismatch_says_to_pick_the_discs_version(self):
        for have, want in (('257', '273'), ('273', '257')):
            with self.subTest(have=have):
                msg = basegate.refusal_message({'result': 0xDEAD0008, 'matched_base': have}, want)
                self.assertIn('Choose the version the Disc reports', msg)
                self.assertNotIn('Install FiiO', msg)
                self.assertNotIn('zip', msg.lower())
        other = basegate.refusal_message({'result': 0xDEAD0008, 'matched_base': '240'}, '257')
        self.assertIn('Install FiiO', other)         # other pairs keep today's advice


class Recovery(trp.Workdir):
    def prepare(self, zip_path):
        first = mock.Mock(verdict={'result': 1, 'meaning': 'x'}, raw=b'', message='m')
        confirm = mock.Mock()
        confirm.recovery_pages = True
        with mock.patch.object(basegate, 'survey_offer', return_value=(None, 'no reference recovery rootfs')):
            with self.assertRaises(flasher.BaseRefused):
                service._prepare_recovery_retry(first, str(self.image), '273', 'log', mock.Mock(), confirm,
                                                zip_path, 'restoring', {}, None)

    def test_the_recovery_zip_must_identify_as_257_or_273(self):
        with mock.patch.object(fr, 'identify_zip', side_effect=fr.WrongVersion('v228')) as ident, \
                mock.patch.object(imagebuild, 'extract_recovery_rootfs') as extract:
            self.prepare('r.zip')
        ident.assert_called_once_with('r.zip', expected=('257', '273'))
        extract.assert_not_called()

    def test_the_no_reference_refusal_names_both_zips(self):
        first = mock.Mock(verdict={'result': 1, 'meaning': 'x'}, raw=b'', message='m')
        confirm = mock.Mock()
        confirm.recovery_pages = True
        with mock.patch.object(basegate, 'survey_offer', return_value=(None, 'no reference recovery rootfs')):
            with self.assertRaises(flasher.BaseRefused) as cm:
                service._prepare_recovery_retry(first, str(self.image), '273', 'log', mock.Mock(), confirm,
                                                None, 'restoring', {}, None)
        self.assertIn("FiiO's official V2.57 or V2.73 firmware ZIP", str(cm.exception))
        self.assertIn('--recovery-zip <V2.57 or V2.73 zip>', str(cm.exception))

    def test_a_273_zip_is_the_reference_too(self):
        snapshot = object()
        opened = []

        @contextlib.contextmanager
        def verified(path, version, workdir):
            opened.append((path, version, workdir))
            yield snapshot

        with mock.patch.object(fr, 'identify_zip', return_value=fr.ZipIdentity('273', 'r.zip')), \
                mock.patch.object(service.firmware_catalogue, 'verified_zip', verified), \
                mock.patch.object(imagebuild, 'extract_recovery_rootfs') as extract:
            self.prepare('r.zip')
        self.assertEqual([o[:2] for o in opened], [('r.zip', '273')])
        self.assertIs(extract.call_args[0][0], snapshot)          # the verified snapshot, not the path
        self.assertEqual(extract.call_args[0][1], '273')

    def test_a_257_zip_is_the_reference(self):
        snapshot = object()
        opened = []

        @contextlib.contextmanager
        def verified(path, version, workdir):
            opened.append((path, version))
            yield snapshot

        with mock.patch.object(fr, 'identify_zip', return_value=fr.ZipIdentity('257', 'r.zip')), \
                mock.patch.object(service.firmware_catalogue, 'verified_zip', verified), \
                mock.patch.object(imagebuild, 'extract_recovery_rootfs') as extract:
            self.prepare('r.zip')
        self.assertEqual(opened, [('r.zip', '257')])
        self.assertIs(extract.call_args[0][0], snapshot)
        self.assertEqual(extract.call_args[0][1], '273')

    def test_a_healthy_disc_never_reads_the_recovery_zip(self):
        flow = t273.RestoreFlow('test_273_recovery_zip_is_the_reference_zip')
        flow.setUp()
        self.addCleanup(flow.doCleanups)
        with mock.patch.object(fr, 'identify_zip') as ident:
            flow.run_restore({'base': '273', 'recovery_zip': 'v257.zip'}, backup=True)
        ident.assert_not_called()
        self.assertEqual(flow.calls['flash'][:2], ('/saved/stock.bin', '273'))
        self.assertEqual(flow.calls['flash'][2], 'v257.zip')   # only passed along, never identified or read


class ExplicitBase(unittest.TestCase):
    def flow(self):
        flow = t273.RestoreFlow('test_273_recovery_zip_is_the_reference_zip')
        flow.setUp()
        self.addCleanup(flow.doCleanups)
        return flow

    def test_explicit_257_never_restores_a_273_or_older_mismatch(self):
        for ver in ('273', '240'):                # saved-backup path
            with self.subTest(path='backup', ver=ver):
                flow = self.flow()
                with self.assertRaises(imagebuild.BuildError) as cm:
                    flow.run_restore({'base': '257'}, mver=ver, backup=True, backup_ver=ver)
                self.assertEqual(cm.exception.code, 'E270')
                flow.mocks['stage'].assert_not_called()
                self.assertNotIn('flash', flow.calls)
        with self.subTest(path='firmware'):       # --firmware path (explicit 273 + ZIP is refused earlier)
            flow = self.flow()
            with self.assertRaises(imagebuild.BuildError) as cm:
                flow.run_restore({'base': '257', 'firmware': 'fw.zip'}, mver='240')
            self.assertEqual(cm.exception.code, 'E270')
            flow.mocks['stage'].assert_not_called()
            self.assertNotIn('flash', flow.calls)

    def test_explicit_257_matching_a_257_backup_restores(self):
        flow = self.flow()
        self.assertTrue(flow.run_restore({'base': '257'}, mver='257', backup=True, backup_ver='257')['ok'])

    def test_explicit_base_must_match_the_install_image(self):
        for base, ver in (('257', '273'), ('240', '257')):
            with self.subTest(base=base):
                with mock.patch.object(service, 'require_firmware_dependencies'), \
                        mock.patch.object(service.bundle, 'data', return_value=__file__), \
                        mock.patch.object(service.state, 'build_dir', return_value='/nonexistent-w'), \
                        mock.patch.object(service.state, 'load', return_value={}), \
                        mock.patch.object(service.state, 'save'), \
                        mock.patch.object(imagebuild, 'extract_stock_rootfs'), \
                        mock.patch.object(imagebuild, 'validate_stock_rootfs', return_value=ver), \
                        mock.patch.object(imagebuild, 'require_installable') as req, \
                        mock.patch.object(service, '_stage_stock') as stage:
                    with self.assertRaises(imagebuild.BuildError) as cm:
                        service.do_install({'firmware': 'fw.zip', 'base': base}, mock.Mock(), lambda s: True)
                self.assertEqual(cm.exception.code, 'E270')
                stage.assert_not_called()


class InstallFromTheV273Zip(unittest.TestCase):
    def run_install(self, params, zip273=True):
        class Stop(Exception):
            pass
        with mock.patch.object(service, 'require_firmware_dependencies'), \
                mock.patch.object(service.bundle, 'data', return_value=__file__), \
                mock.patch.object(service.state, 'build_dir', return_value='/nonexistent-w'), \
                mock.patch.object(service.state, 'load', return_value={}), \
                mock.patch.object(service.state, 'save'), \
                mock.patch.object(service, '_zip273', create=True, return_value=zip273), \
                mock.patch.object(otaset, 'fetch') as fetch, \
                mock.patch.object(otaset, 'stock_rootfs_from_zip', create=True) as from_zip, \
                mock.patch.object(imagebuild, 'extract_stock_rootfs') as extract, \
                mock.patch.object(imagebuild, 'validate_stock_rootfs', return_value='273'), \
                mock.patch.object(imagebuild, 'require_installable'), \
                mock.patch.object(service, '_stage_stock', side_effect=Stop) as stage:
            try:
                service.do_install(dict(params, no_ota=True), mock.Mock(), lambda s: True)
            except Stop:
                pass
            except imagebuild.BuildError as exc:
                return exc, fetch, from_zip, extract, stage
        return None, fetch, from_zip, extract, stage

    def test_the_v273_zip_is_read_through_the_ota_set_verifier_not_the_generic_zip_step(self):
        for params in ({'firmware': 'v273.zip'}, {'firmware': 'v273.zip', 'base': '273'}):
            with self.subTest(params=params):
                exc, fetch, from_zip, extract, stage = self.run_install(dict(params))
                self.assertNotEqual(getattr(exc, 'code', None), 'E270')   # later build steps are not under test
                self.assertEqual(from_zip.call_args.args[0], 'v273.zip')
                fetch.assert_not_called()
                extract.assert_not_called()

    def test_another_zip_or_base_with_273_is_still_refused(self):
        for params, zip273 in (({'firmware': 'v257.zip', 'base': '273'}, False),
                               ({'firmware': 'v273.zip', 'base': '257'}, True)):
            with self.subTest(params=params):
                exc, fetch, from_zip, extract, stage = self.run_install(dict(params), zip273)
                self.assertEqual(exc.code, 'E270')
                for m in (fetch, from_zip, stage):
                    m.assert_not_called()


class UnrecordedBackup(unittest.TestCase):
    def plan(self, manifest):
        with mock.patch.object(fr, '_backup_problem', return_value=('273', '/saved/stock.bin', None)), \
                mock.patch.object(state, 'current_generation', return_value='g0'), \
                mock.patch.object(state, 'read_manifest', return_value=manifest):
            return fr.plan_restore('273')

    def test_only_a_backup_recorded_as_273_is_reused(self):
        self.assertEqual(self.plan({'main_os_ver': '273'}).action, 'backup')
        for m in (None, {}, {'main_os_ver': '257'}):
            with self.subTest(manifest=m):
                self.assertEqual(self.plan(m).action, 'firmware')


class BackupEligibility(unittest.TestCase):
    def usable(self, validate):
        with mock.patch.object(state, 'pointer_status', return_value=('ok', '')), \
                mock.patch.object(state, 'have_stock_image', return_value=True), \
                mock.patch.object(state, 'current_generation', return_value='g0'), \
                mock.patch.object(state, 'read_manifest', return_value={'main_os_ver': '273'}), \
                mock.patch.object(state, 'stock_paths', return_value=('/saved/stock.bin', '')), \
                mock.patch.object(imagebuild, 'validate_stock_rootfs', **validate):
            return service._usable_273_backup()

    def test_only_a_valid_273_image_counts(self):
        self.assertTrue(self.usable({'return_value': '273'}))
        self.assertFalse(self.usable({'return_value': '257'}))
        self.assertFalse(self.usable({'side_effect': imagebuild.BuildError('bad', code='E999')}))


if __name__ == '__main__':
    unittest.main()
