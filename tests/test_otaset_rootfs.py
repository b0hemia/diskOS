# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
"""Stock V2.73 rootfs from the OTA set, through the same main_os/ota_v* step the ZIP path uses.

Offline: small synthetic encrypted sets (test_otaset.SyntheticSet), never FiiO's files. The final gate,
validate_stock_rootfs, needs a real squashfs, so the synthetic tests stand it in and check how it is called.
"""
import hashlib
import os
import tempfile
import unittest
import zipfile
from unittest import mock

from diskos_installer import imagebuild, otaset, otaset_pins
from diskos_installer.errors import BuildError
from test_otaset import RESEARCH, SyntheticSet, needs_crypto

V273 = ('a6d97396d265c9df9ae7fcedc23df34fd1b1f7da30f2e0100f887380007f0073', 81620992)


class PinTests(unittest.TestCase):
    def test_rootfs_pin_273(self):
        self.assertEqual(imagebuild.PINNED_ROOTFS['273'], V273)
        self.assertLessEqual(V273[1], imagebuild.IMG_SIZE)

    def test_rootfs_pin_equals_the_ota_set_image_pin(self):
        kind, _name, size, sha = otaset_pins.IMAGES[1]
        self.assertEqual((kind, (sha, size)), ('rootfs', imagebuild.PINNED_ROOTFS['273']))


@needs_crypto
class OtaSetRootfsTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = tmp.name
        self.work = os.path.join(self.root, 'work')
        os.makedirs(self.work)
        self.out = os.path.join(self.root, 'stock_rootfs.squashfs')
        self.s = SyntheticSet()
        patcher = self.s.patch()
        patcher.start()
        self.addCleanup(patcher.stop)
        image = self.s.images['rootfs.squashfs']
        pin = (hashlib.sha256(image).hexdigest(), len(image))
        patcher = mock.patch.dict(imagebuild.PINNED_ROOTFS, {'273': pin})
        patcher.start()
        self.addCleanup(patcher.stop)

    def write_set(self, files=None, sub=''):
        set_dir = os.path.join(self.root, 'set', sub)
        os.makedirs(set_dir, exist_ok=True)
        for name, data in (files or self.s.files).items():
            with open(os.path.join(set_dir, name), 'wb') as f:
                f.write(data)
        return set_dir

    def gate(self, result='273'):
        seen = {}

        def validate(path, rep=None, allow_override=True):
            with open(path, 'rb') as f:
                seen.update(data=f.read(), allow_override=allow_override, published=os.path.exists(self.out))
            if isinstance(result, BaseException):
                raise result
            return result
        return seen, mock.patch.object(imagebuild, 'validate_stock_rootfs', side_effect=validate)

    def assertCode(self, code, fn, *args):
        with self.assertRaises(BuildError) as caught:
            fn(*args)
        self.assertEqual(caught.exception.code, code)

    def test_good_set_through_the_shared_step_and_the_pin_gate(self):
        set_dir = self.write_set()
        seen, gate = self.gate()
        step = mock.patch.object(imagebuild, 'extract_rootfs_from_ota_dir',
                                 wraps=imagebuild.extract_rootfs_from_ota_dir)
        with gate, step as spy:
            self.assertEqual(otaset.stock_rootfs(set_dir, self.out, self.work), '273')
        self.assertEqual(spy.call_args.args[0], set_dir)
        self.assertEqual(seen, {'data': self.s.images['rootfs.squashfs'], 'allow_override': False,
                                'published': False})
        with open(self.out, 'rb') as f:
            self.assertEqual(f.read(), self.s.images['rootfs.squashfs'])

    def test_zip_path_uses_the_same_step_and_gives_the_same_bytes(self):
        fw_zip = os.path.join(self.root, 'fw.zip')
        with zipfile.ZipFile(fw_zip, 'w') as z:
            for name, data in self.s.files.items():
                z.writestr('SNOWSKY_DISC_update/main_os/ota_v273/' + name, data)
        step = mock.patch.object(imagebuild, 'extract_rootfs_from_ota_dir',
                                 wraps=imagebuild.extract_rootfs_from_ota_dir)
        with step as spy:
            imagebuild.extract_stock_rootfs(fw_zip, self.out, self.work)
        spy.assert_called_once()
        with open(self.out, 'rb') as f:
            self.assertEqual(f.read(), self.s.images['rootfs.squashfs'])

    def test_gate_refusal_publishes_nothing(self):
        set_dir = self.write_set()
        _seen, gate = self.gate(BuildError('untested', code='E221'))
        with gate:
            self.assertCode('E221', otaset.stock_rootfs, set_dir, self.out, self.work)
        self.assertFalse(os.path.exists(self.out))
        self.assertEqual(os.listdir(self.work), [])

    def test_other_version_from_the_gate_is_refused(self):
        set_dir = self.write_set()
        _seen, gate = self.gate('257')
        with gate:
            self.assertCode('E266', otaset.stock_rootfs, set_dir, self.out, self.work)
        self.assertFalse(os.path.exists(self.out))

    def test_unverified_set_is_refused_before_assembly(self):
        name = self.s.order[-1]
        flipped = bytearray(self.s.files[name])
        flipped[-1] ^= 1  # same length: refused by the pin hash, not the size check
        set_dir = self.write_set(dict(self.s.files, **{name: bytes(flipped)}))
        _seen, gate = self.gate()
        with gate as validate:
            self.assertCode('E263', otaset.stock_rootfs, set_dir, self.out, self.work)
        validate.assert_not_called()
        self.assertFalse(os.path.exists(self.out))

    def test_shared_step_checks_on_a_set_directory(self):
        rootfs = sorted(n for n in self.s.files if n.startswith('rootfs.squashfs.0'))
        missing = {n: d for n, d in self.s.files.items() if n != rootfs[2]}
        self.assertCode('E212', imagebuild.extract_rootfs_from_ota_dir,
                        self.write_set(missing, 'missing'), self.out, self.work)
        short = {n: d for n, d in self.s.files.items() if n != rootfs[-1]}
        short[rootfs[-1].replace('.0005.', '.0004.')] = self.s.files[rootfs[-1]]
        self.assertCode('E212', imagebuild.extract_rootfs_from_ota_dir,
                        self.write_set(short, 'dup'), self.out, self.work)
        self.assertFalse(os.path.exists(self.out))

    # --- FiiO's V2.73 ZIP: whole-file pin, then every main_os/ota_v273 member against the same pins ----------
    def make_zip(self, files=None, extra=(), drop=(), twice=()):
        path = os.path.join(self.root, 'v273.zip')
        with zipfile.ZipFile(path, 'w') as z:
            z.writestr('main_os/', b'')
            z.writestr('ota_config.in', b'x')
            z.writestr('recovery/ota_v18/ota_update.in.enc', b'recovery files are not read here')
            for name, data in (files or self.s.files).items():
                if name not in drop:
                    z.writestr('main_os/ota_v273/' + name, data)
            for name, data in extra:
                z.writestr('main_os/ota_v273/' + name, data)
            for name in twice:
                with self.assertWarns(UserWarning):
                    z.writestr('main_os/ota_v273/' + name, self.s.files[name])
        return path

    def zip_stock(self, path, pin_ok=True, result='273'):
        def stream(source, pin, output=None, check=None):
            if not pin_ok:
                raise ValueError('pin')
            while True:
                chunk = source.read(1 << 20)
                if not chunk:
                    break
                output.write(chunk)

        verify = mock.patch.object(otaset.firmware_catalogue, '_verify_stream', side_effect=stream)
        seen, gate = self.gate(result)
        with verify as v, gate as g:
            try:
                return otaset.stock_rootfs_from_zip(path, self.out, self.work), v, g
            except BuildError as exc:
                return exc, v, g

    def test_zip273_good_goes_through_stock_rootfs_and_gives_the_same_bytes(self):
        step = mock.patch.object(otaset, 'stock_rootfs', wraps=otaset.stock_rootfs)
        with step as spy:
            got, verify, _gate = self.zip_stock(self.make_zip())
        self.assertEqual(got, '273')
        verify.assert_called_once()
        self.assertEqual(verify.call_args[0][1], otaset.firmware_catalogue._pin('273'))
        self.assertEqual(verify.call_args[1]['output'] is not None, True)   # hashed while copying to the snapshot
        spy.assert_called_once()                                    # the OTA-set verifier, not a second one
        with open(self.out, 'rb') as f:
            self.assertEqual(f.read(), self.s.images['rootfs.squashfs'])
        self.assertEqual(os.listdir(self.work), [])

    def test_zip273_not_matching_the_whole_file_pin_is_refused_first(self):
        got, _verify, gate = self.zip_stock(self.make_zip(), pin_ok=False)
        self.assertEqual((type(got), got.code), (otaset.OtaSetError, 'E271'))
        gate.assert_not_called()
        self.assertFalse(os.path.exists(self.out))

    def test_zip273_is_parsed_from_the_verified_snapshot_not_the_path(self):
        good = self.make_zip()
        evil = os.path.join(self.root, 'evil.zip')
        with zipfile.ZipFile(evil, 'w') as z:                         # parses fine, but is not the verified file
            z.writestr('main_os/ota_v273/other', b'unverified')
        with open(good, 'rb') as f:
            good_bytes = f.read()

        def swap_after_hashing(source, pin, output=None, check=None):
            while True:
                chunk = source.read(1 << 20)
                if not chunk:
                    break
                output.write(chunk)

        opened = []
        real_zip = zipfile.ZipFile

        def spy(file, *a, **k):
            if not opened:
                os.replace(evil, good)
            opened.append(file)
            return real_zip(file, *a, **k)

        with mock.patch.object(otaset.firmware_catalogue, '_verify_stream', side_effect=swap_after_hashing), \
                mock.patch('zipfile.ZipFile', side_effect=spy):
            seen, gate = self.gate('273')
            with gate:
                got = otaset.stock_rootfs_from_zip(good, self.out, self.work)
        self.assertEqual(got, '273')
        self.assertTrue(opened and all(not isinstance(o, str) for o in opened))   # never reopened by path
        with open(self.out, 'rb') as f:
            self.assertEqual(f.read(), self.s.images['rootfs.squashfs'])
        self.assertNotEqual(open(good, 'rb').read(), good_bytes)      # the swap really happened

    def test_zip273_member_problems_are_refused_with_e271(self):
        name = self.s.order[-1]
        flipped = bytearray(self.s.files[name])
        flipped[-1] ^= 1
        short = self.s.files[name][:-1]
        for label, options in (
                ('changed', {'files': dict(self.s.files, **{name: bytes(flipped)})}),
                ('truncated', {'files': dict(self.s.files, **{name: short})}),
                ('missing', {'drop': (name,)}),
                ('extra', {'extra': (('rootfs.squashfs.0099.' + '0' * 64 + '.enc', b'x'),)}),
                ('twice', {'twice': (name,)})):
            with self.subTest(label):
                got, _verify, gate = self.zip_stock(self.make_zip(**options))
                self.assertEqual((type(got), got.code), (otaset.OtaSetError, 'E271'), str(got))
                gate.assert_not_called()
                self.assertFalse(os.path.exists(self.out))
                self.assertEqual(os.listdir(self.work), [])

    def test_zip273_with_a_bad_manifest_signature_reaches_the_ota_set_signature_check(self):
        from test_otaset import _new_key
        bad = SyntheticSet(sign_key=_new_key())                    # every file matches its pin; the signature is not FiiO's
        with bad.patch():
            got, _verify, gate = self.zip_stock(self.make_zip(bad.files))
        self.assertEqual((type(got), got.code), (otaset.OtaSetError, 'E264'))
        gate.assert_not_called()

    def test_zip273_other_version_from_the_gate_is_refused(self):
        got, _verify, _gate = self.zip_stock(self.make_zip(), result='257')
        self.assertEqual(got.code, 'E266')
        self.assertFalse(os.path.exists(self.out))

    def test_zip_errors_unchanged(self):
        fw_zip = os.path.join(self.root, 'empty.zip')
        with zipfile.ZipFile(fw_zip, 'w') as z:
            z.writestr('readme.txt', b'x')
        self.assertCode('E210', imagebuild.extract_stock_rootfs, fw_zip, self.out, self.work)
        with zipfile.ZipFile(fw_zip, 'w') as z:
            for top in ('a', 'b'):
                z.writestr(top + '/main_os/ota_v1/ota_update.in.enc', self.s.files['ota_update.in.enc'])
        self.assertCode('E210', imagebuild.extract_stock_rootfs, fw_zip, self.out, self.work)


REAL_ZIP = os.environ.get('DISKOS_FW273_ZIP', '')


@needs_crypto
@unittest.skipUnless(os.path.isfile(REAL_ZIP), 'FiiO V2.73 ZIP not present locally (never stored in the repo)')
class RealZipTests(unittest.TestCase):
    def test_the_official_zip_gives_the_pinned_rootfs(self):
        with tempfile.TemporaryDirectory() as root:
            work, out = os.path.join(root, 'work'), os.path.join(root, 'rootfs.squashfs')
            os.makedirs(work)
            with mock.patch.object(imagebuild, 'validate_stock_rootfs', return_value='273'):
                self.assertEqual(otaset.stock_rootfs_from_zip(REAL_ZIP, out, work), '273')
            with open(out, 'rb') as f:
                data = f.read()
        self.assertEqual((hashlib.sha256(data).hexdigest(), len(data)), V273)


class RealGateTests(unittest.TestCase):
    """stock_rootfs with imagebuild._validate_stock_version REAL (version and pin gate, synthetic pin).
    Only the unsquashfs version read and the chunk decrypt are stood in: extraction writes `image` itself."""

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = os.path.join(tmp.name, 'work')
        os.makedirs(self.work)
        self.out = os.path.join(tmp.name, 'stock_rootfs.squashfs')
        with open(self.out, 'wb') as f:
            f.write(b'previous')
        self.image = b'hsqs' + bytes(range(256)) * 20
        pin = (hashlib.sha256(self.image).hexdigest(), len(self.image))
        for patcher in (mock.patch.dict(imagebuild.PINNED_ROOTFS, {'273': pin}),
                        mock.patch.object(otaset, 'verify_set')):
            patcher.start()
            self.addCleanup(patcher.stop)

    def run_stock(self, written, mver='273'):
        """stock_rootfs where the shared extract step writes `written` and the version read reports mver."""
        seen = {'dirs': []}

        def extract(ota_dir, out, workdir, rep=None):
            seen['dirs'].append((out, workdir))
            with open(out, 'wb') as f:
                f.write(written)

        def validate(path, rep=None, allow_override=True):
            seen['validated'] = True
            return imagebuild._validate_stock_version(path, 'SNOWSKY_DISC', mver, rep or mock.Mock(), allow_override)
        with mock.patch.object(imagebuild, 'extract_rootfs_from_ota_dir', side_effect=extract), \
                mock.patch.object(imagebuild, 'validate_stock_rootfs', side_effect=validate):
            try:
                return otaset.stock_rootfs('set', self.out, self.work, mock.Mock()), seen
            except BuildError as exc:
                return exc, seen

    def assertRefused(self, code, written, mver='273'):
        exc, seen = self.run_stock(written, mver)
        self.assertIsInstance(exc, BuildError)
        self.assertEqual(exc.code, code)
        with open(self.out, 'rb') as f:
            self.assertEqual(f.read(), b'previous')   # an existing destination survives every refusal
        self.assertEqual(os.listdir(self.work), [])
        return seen

    def test_genuine_shaped_273_passes_the_real_gate(self):
        mver, seen = self.run_stock(self.image)
        self.assertEqual(mver, '273')
        with open(self.out, 'rb') as f:
            self.assertEqual(f.read(), self.image)
        self.assertEqual(os.listdir(self.work), [])
        (staged, tmp), = seen['dirs']
        self.assertEqual(os.path.dirname(staged), tmp)
        self.assertEqual(os.path.dirname(tmp), self.work)   # a fresh dir under workdir, not workdir itself

    def test_wrong_plaintext_sha(self):
        self.assertRefused('E224', b'hsqs' + bytes(reversed(self.image[4:])))

    def test_short_output_is_refused_before_validation(self):
        self.assertNotIn('validated', self.assertRefused('E224', self.image[:-1]))

    def test_zero_padded_output_is_refused_before_validation(self):
        padded = self.image + bytes(512)
        self.assertNotIn('validated', self.assertRefused('E224', padded))
        # the restore-side validator alone would have passed it: the exact-size check is what refuses
        path = self.out + '.padded'
        with open(path, 'wb') as f:
            f.write(padded)
        self.assertEqual(imagebuild._validate_stock_version(path, 'SNOWSKY_DISC', '273', mock.Mock(), False), '273')

    def test_wrong_version(self):
        self.assertRefused('E224', self.image, mver='257')   # real pin of another version: no match
        self.assertRefused('E221', self.image, mver='999')   # untested version

    def test_concurrent_calls_do_not_share_staging(self):
        _a, seen_a = self.run_stock(self.image)
        _b, seen_b = self.run_stock(self.image)
        self.assertNotEqual(seen_a['dirs'][0][1], seen_b['dirs'][0][1])


    @needs_crypto
    def test_missing_chunk_through_stock_rootfs(self):
        s = SyntheticSet()
        with s.patch(), tempfile.TemporaryDirectory() as root:
            set_dir = os.path.join(root, 'set')
            os.makedirs(set_dir)
            rootfs = sorted(n for n in s.files if n.startswith('rootfs.squashfs.0'))
            for name, data in s.files.items():
                if name != rootfs[2]:
                    with open(os.path.join(set_dir, name), 'wb') as f:
                        f.write(data)
            with self.assertRaises(BuildError) as cm:
                otaset.stock_rootfs(set_dir, self.out, self.work)
        self.assertEqual(cm.exception.code, 'E212')
        with open(self.out, 'rb') as f:
            self.assertEqual(f.read(), b'previous')
        self.assertEqual(os.listdir(self.work), [])


@needs_crypto
@unittest.skipUnless(RESEARCH and os.path.isdir(RESEARCH), 'set DISKOS_OTASET_RESEARCH to a verified main_os set')
class ResearchCopyTests(unittest.TestCase):
    def test_stock_rootfs_gives_the_pinned_rootfs(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = os.path.join(tmp, 'rootfs.squashfs')
            self.assertEqual(otaset.stock_rootfs(RESEARCH, out, tmp), '273')
            digest = hashlib.sha256()
            with open(out, 'rb') as f:
                for block in iter(lambda: f.read(1 << 20), b''):
                    digest.update(block)
            self.assertEqual((digest.hexdigest(), os.path.getsize(out)), V273)


if __name__ == '__main__':
    unittest.main()
