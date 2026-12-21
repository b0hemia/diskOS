# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
"""V2.73 OTA-set source. Offline: a fake opener serves a synthetic set signed with a throwaway key.

The opt-in integration test (DISKOS_OTASET_RESEARCH=<main_os ota_v273 dir>) reassembles a verified copy read from
disk and must reproduce the pinned xImage and rootfs hashes. It never downloads anything.
"""
import hashlib
import http.client
import inspect
import io
import multiprocessing
import os
import secrets
import socket
import tempfile
import time
import types
import unittest
import urllib.error
from unittest import mock

from diskos_installer import imagebuild, otaset
from diskos_installer.errors import BuildError

BASE = 'https://discpick.fiio.net/v273/main_os/ota_v273/'
CHUNK = 1024


def _crypto():
    try:
        import Crypto.Cipher.AES, Crypto.PublicKey.ECC, Crypto.Signature.DSS  # noqa: F401,E401
        return True
    except ImportError:
        return False


HAVE_CRYPTO = _crypto()
# Without pycryptodome only the download-phase refusals run: their stand-in ciphertext and signature are never used.
needs_crypto = unittest.skipUnless(HAVE_CRYPTO, 'requires pycryptodome (installer requirements.txt)')


def _new_key():
    from Crypto.PublicKey import ECC
    return ECC.generate(curve='P-256')


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _encrypt(plain):
    """openssl enc -aes-256-cbc -pbkdf2 -k fo123 (the format imagebuild decrypts)."""
    salt = secrets.token_bytes(8)
    pad = 16 - len(plain) % 16
    if not HAVE_CRYPTO:
        return b'Salted__' + salt + secrets.token_bytes(len(plain) + pad)
    from Crypto.Cipher import AES
    keyiv = imagebuild._pbkdf2_sha256(b'fo123', salt, 10000, 48)
    return b'Salted__' + salt + AES.new(keyiv[:32], AES.MODE_CBC, keyiv[32:]).encrypt(plain + bytes([pad]) * pad)


def _encrypt_raw(plain):
    """Same container, no PKCS7 padding: decrypting it must fail the padding check."""
    from Crypto.Cipher import AES
    salt = secrets.token_bytes(8)
    keyiv = imagebuild._pbkdf2_sha256(b'fo123', salt, 10000, 48)
    return b'Salted__' + salt + AES.new(keyiv[:32], AES.MODE_CBC, keyiv[32:]).encrypt(plain)


class SyntheticSet:
    """A small main_os set laid out like FiiO's, plus matching pins. `tamper` hooks change one thing."""

    def __init__(self, key=None, sign_key=None, list_edit=None, manifest_edit=None, image_pin_edit=None,
                 cipher_edit=None, kernel_sha=None, misname_chunk=None):
        key = key or (_new_key() if HAVE_CRYPTO else None)
        sign_key = sign_key or key
        self.images = {'xImage': secrets.token_bytes(3 * CHUNK + 100),
                       'rootfs.squashfs': b'hsqs' + secrets.token_bytes(5 * CHUNK)}
        files, self.file_sha = {}, {}
        self.order = ['manifest.sha256', 'manifest.sha256.sig', 'ota_v273.ok', 'ota_update.in.enc']
        lists, chunks, update_in = [], [], 'ota_version=273\n\n'
        for kind, name in (('kernel', 'xImage'), ('rootfs', 'rootfs.squashfs')):
            blob = self.images[name]
            parts = [blob[i:i + CHUNK] for i in range(0, len(blob), CHUNK)]
            hashes = [_sha(p) for p in parts]
            listing = '\n'.join(list_edit(hashes) if list_edit and kind == 'kernel' else hashes) + '\n'
            file_sha = kernel_sha if kernel_sha and kind == 'kernel' else _sha(blob)
            self.file_sha[name] = prev = file_sha
            list_name = 'ota_sha256_%s.%s.enc' % (name, prev)
            files[list_name] = _encrypt(listing.encode())
            lists.append(list_name)
            for i, part in enumerate(parts):
                chunk_name = '%s.%04d.%s.enc' % (name, i, prev)
                if misname_chunk is not None and kind == 'kernel' and i == misname_chunk:
                    chunk_name = '%s.%04d.%s.enc' % (name, i, 'b' * 64)  # content right, name not the chain's
                files[chunk_name] = _encrypt(part)
                if cipher_edit and kind == 'rootfs' and i == 2:
                    files[chunk_name] = cipher_edit(files[chunk_name])
                chunks.append(chunk_name)
                prev = hashes[i]
            update_in += 'img_type=%s\nimg_name=%s\nimg_size=%d\nimg_sha256=%s\n\n' % (kind, name, len(blob), file_sha)
        self.order += lists + chunks
        files['ota_update.in.enc'] = _encrypt(update_in.encode())
        files['ota_v273.ok'] = b''
        lines = ['SHA256(ota/%s)= %s' % (n, _sha(files[n])) for n in lists + chunks + ['ota_update.in.enc']]
        lines.append('SHA256(ota/manifest.sha256)= ' + '0' * 64)  # the real manifest lists itself with a stale hash
        if manifest_edit:
            lines = manifest_edit(lines)
        files['manifest.sha256'] = ('\n'.join(lines) + '\n').encode()
        if key is None:  # stand-ins for the crypto-free download tests
            files['manifest.sha256.sig'] = secrets.token_bytes(70)
            pem = b'-----BEGIN PUBLIC KEY-----\nstand-in\n-----END PUBLIC KEY-----\n'
        else:
            from Crypto.Hash import SHA256
            from Crypto.Signature import DSS
            files['manifest.sha256.sig'] = DSS.new(sign_key, 'fips-186-3', encoding='der').sign(
                SHA256.new(files['manifest.sha256']))
            pem = key.public_key().export_key(format='PEM').encode()
        self.files = files
        images = tuple((kind, name, len(self.images[name]), self.file_sha[name])
                       for kind, name in (('kernel', 'xImage'), ('rootfs', 'rootfs.squashfs')))
        if image_pin_edit:
            images = image_pin_edit(images)
        self.pins_module = types.SimpleNamespace(
            VERSION='273', BASE_URL=BASE, PUBLIC_KEY_PEM=pem, PUBLIC_KEY_SHA256=_sha(pem),
            UPDATE_IN_SHA256=_sha(update_in.encode()), IMAGES=images,
            FILES=tuple((n, len(files[n]), _sha(files[n])) for n in self.order))

    def patch(self):
        return mock.patch.object(otaset, 'PINS', otaset._load(self.pins_module))


class FakeResponse(io.BytesIO):
    def __init__(self, body, status=200, length='auto'):
        super().__init__(body)
        self.status = status
        self.headers = {} if length is None else {'Content-Length': str(len(body) if length == 'auto' else length)}
        self.largest_read = self.total_read = 0

    def read(self, n=-1):
        self.largest_read = max(self.largest_read, n)
        data = super().read(n)
        self.total_read += len(data)
        return data

    def read1(self, n=-1):
        return self.read(n)


class FakeOpener:
    """Serves `files` by URL basename. `routes` maps a basename to a list of per-attempt overrides."""

    def __init__(self, files, routes=None):
        self.files, self.routes, self.log, self.responses = files, routes or {}, [], []

    def open(self, request, timeout=None):
        url = request.full_url
        self.log.append((url, dict(request.header_items()), timeout))
        name = url.rsplit('/', 1)[-1]
        plan = self.routes.get(name)
        step = plan.pop(0) if plan else None
        if callable(step):
            step = step(url)
        if isinstance(step, Exception):
            raise step
        if isinstance(step, FakeResponse):
            response = step
        else:
            if not url.startswith(BASE) or name not in self.files:
                raise urllib.error.HTTPError(url, 404, 'Not Found', {}, None)
            response = FakeResponse(self.files[name])
        self.responses.append(response)
        return response


def _redirect(location):
    return lambda url: urllib.error.HTTPError(url, 302, 'Found', {'Location': location}, None)


class StalledOpener:
    def __init__(self, prefix, stalled):
        self.prefix, self.stalled = prefix, stalled

    def makefile(self, mode):
        class Wire(io.BytesIO):
            def readline(wire, *args):
                line = super().readline(*args)
                if not line:
                    self.stalled.value = 1
                    time.sleep(2)
                return line
        return Wire(self.prefix)

    def open(self, request, timeout=None):
        response = http.client.HTTPResponse(self)
        response.begin()
        return response


class WorkerTests(unittest.TestCase):
    def test_watchdog(self):
        with mock.patch.object(multiprocessing, 'parent_process') as parent, \
                mock.patch.object(time, 'monotonic', return_value=10), \
                mock.patch.object(otaset, 'wait') as wait, mock.patch.object(os, '_exit') as exit_now:
            for expires, ready in ((15, [parent().sentinel]), (9, [])):
                wait.return_value = ready
                otaset._watchdog(expires)
                wait.assert_called_with([parent().sentinel], max(0, expires - 10))
                exit_now.assert_called_with(1)
            self.assertEqual(exit_now.call_count, 2)

    def test_late_start_is_reaped(self):
        ctx = multiprocessing.get_context('spawn')
        now = [0.0]
        pending = []

        def defer(*, target, daemon):
            return types.SimpleNamespace(start=lambda: pending.append(target))

        def expire(*args, **kwargs):
            now[0] = 1.0

        with mock.patch.object(ctx, 'Process') as factory, \
                mock.patch.object(otaset.threading, 'Thread', side_effect=defer), \
                mock.patch.object(otaset, 'wait_for_start', side_effect=expire):
            proc = factory.return_value
            with tempfile.TemporaryDirectory() as root, \
                    self.assertRaisesRegex(BuildError, 'too long'):
                otaset.fetch(root, deadline=0.2, clock=lambda: now[0])
            proc.close.assert_not_called()
            self.assertEqual(len(pending), 1)
            pending[0]()
            proc.start.assert_called_once_with()
            proc.kill.assert_called_once_with()
            proc.join.assert_called_once_with()
            proc.close.assert_called_once_with()

    def stalled(self, suffix, cancel=False):
        reached = multiprocessing.get_context('spawn').RawValue('i', 0)
        opener = StalledOpener(b'HTTP/1.1 200 OK\r\n' + suffix, reached)
        with tempfile.TemporaryDirectory() as root:
            start = time.monotonic()
            with self.assertRaises(BuildError) as cm:
                otaset.fetch(root, opener=opener, deadline=5 if cancel else 0.7, retries=1,
                             cancel=lambda: cancel and reached.value)
            self.assertLess(time.monotonic() - start, 1.5)
            self.assertEqual(reached.value, 1)
            self.assertEqual(cm.exception.code, 'E268' if cancel else 'E260')
            if not cancel:
                self.assertIn('too long', str(cm.exception))
            self.assertEqual(os.listdir(root), [])

    def test_cancel_during_headers(self):
        self.stalled(b'', cancel=True)

    def test_worker_returns_binary_data_for_parent_verification(self):
        data = b'a\x00b'
        with tempfile.TemporaryDirectory() as root:
            pins = otaset.PINS._replace(files={'file': (len(data), _sha(data))})
            with mock.patch.object(otaset, 'PINS', pins), mock.patch.object(otaset, 'verify_set'):
                otaset.fetch(root, opener=FakeOpener({'file': data}), deadline=2, retries=1)
            with open(os.path.join(root, 'file'), 'rb') as f:
                self.assertEqual(f.read(), data)

    def test_stalled_headers(self):
        self.stalled(b'X-Test: pending\r\n')

    def test_stalled_chunked_trailers(self):
        self.stalled(b'Transfer-Encoding: chunked\r\n\r\n1\r\nx\r\n0\r\nX-Test: pending\r\n')


class OtaSetTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = tmp.name
        # Stateful fakes share logs, clocks and nested writers with this test.
        inline = mock.patch.object(otaset, '_supervised', lambda *a: otaset._receive(*a[:-1]), create=True)
        inline.start()
        self.addCleanup(inline.stop)

    def run_prepare(self, synthetic, opener=None, **kw):
        opener = opener or FakeOpener(synthetic.files)
        kw.setdefault('sleep', lambda s: None)
        with synthetic.patch():
            return otaset.prepare(self.root, opener=opener, **kw), opener

    def assertCode(self, code, synthetic, opener=None, **kw):
        with self.assertRaises(BuildError) as cm:
            self.run_prepare(synthetic, opener, **kw)
        self.assertEqual(cm.exception.code, code, str(cm.exception))
        self.assertFalse(os.path.exists(os.path.join(self.root, 'images_v273', 'rootfs.squashfs')))
        return cm.exception

    @needs_crypto
    def test_good_set(self):
        s = SyntheticSet()
        images, opener = self.run_prepare(s)
        self.assertEqual(images.version, '273')
        with open(images.kernel, 'rb') as f:
            self.assertEqual(f.read(), s.images['xImage'])
        with open(images.rootfs, 'rb') as f:
            self.assertEqual(f.read(), s.images['rootfs.squashfs'])
        self.assertEqual([url for url, _h, _t in opener.log], [BASE + n for n in s.order])
        for _url, headers, timeout in opener.log:
            self.assertEqual(headers.get('User-agent'), 'Mozilla/5.0')
            self.assertTrue(0 < timeout <= 20)
        for response in opener.responses:
            self.assertLessEqual(response.largest_read, otaset.READ_SIZE)
        self.assertEqual(sorted(n for n in os.listdir(os.path.join(self.root, 'ota_v273'))), sorted(s.order))

    @needs_crypto
    def test_bad_signature(self):
        self.assertCode('E264', SyntheticSet(sign_key=_new_key()))

    def test_key_bytes_must_match_their_pin(self):
        s = SyntheticSet()
        s.pins_module.PUBLIC_KEY_SHA256 = '0' * 64
        with self.assertRaises(BuildError) as cm:
            otaset._load(s.pins_module)
        self.assertEqual(cm.exception.code, 'E264')

    @needs_crypto
    def test_manifest_mismatch(self):
        def edit(lines):
            name = lines[3].split('(ota/', 1)[1].split(')', 1)[0]
            return lines[:3] + ['SHA256(ota/%s)= %s' % (name, 'f' * 64)] + lines[4:]
        self.assertCode('E265', SyntheticSet(manifest_edit=edit))

    @needs_crypto
    def test_manifest_missing_entry(self):
        self.assertCode('E265', SyntheticSet(manifest_edit=lambda lines: lines[1:]))

    def test_pin_mismatch(self):
        s = SyntheticSet()
        name = s.order[6]
        bad = bytearray(s.files[name])
        bad[-1] ^= 1
        opener = FakeOpener(s.files, {name: [FakeResponse(bytes(bad))]})
        self.assertCode('E263', s, opener)
        self.assertEqual(sorted(os.listdir(os.path.join(self.root, 'ota_v273'))), sorted(s.order[:6]))

    def test_truncated_file_is_retried_then_refused(self):
        s = SyntheticSet()
        name = s.order[6]  # a real chunk (order[4:6] are the encrypted lists)
        short = [FakeResponse(s.files[name][:-10], length=len(s.files[name])) for _ in range(3)]
        opener = FakeOpener(s.files, {name: short})
        self.assertCode('E262', s, opener)
        self.assertEqual([u for u, _h, _t in opener.log].count(BASE + name), 3)

    @needs_crypto
    def test_truncated_once_then_good(self):
        s = SyntheticSet()
        name = s.order[6]
        opener = FakeOpener(s.files, {name: [FakeResponse(s.files[name][:5], length=None)]})
        images, _ = self.run_prepare(s, opener)
        self.assertTrue(os.path.isfile(images.rootfs))

    def test_oversized_file_is_refused_without_retry(self):
        s = SyntheticSet()
        name = s.order[5]
        big = FakeResponse(s.files[name] + b'x' * (1 << 20), length=None)
        opener = FakeOpener(s.files, {name: [big]})
        self.assertCode('E262', s, opener)
        self.assertEqual([u for u, _h, _t in opener.log].count(BASE + name), 1)
        self.assertLessEqual(big.total_read, len(s.files[name]) + 1)

    def test_content_length_disagreeing_with_pin(self):
        s = SyntheticSet()
        name = s.order[5]
        opener = FakeOpener(s.files, {name: [FakeResponse(s.files[name], length=len(s.files[name]) + 1)]})
        self.assertCode('E262', s, opener)

    def test_redirect_to_other_host_is_refused(self):
        s = SyntheticSet()
        opener = FakeOpener(s.files, {'manifest.sha256': [_redirect('https://evil.example/manifest.sha256')]})
        self.assertCode('E261', s, opener)
        self.assertEqual(len(opener.log), 1)

    def test_redirect_to_plain_http_is_refused(self):
        s = SyntheticSet()
        opener = FakeOpener(s.files, {'manifest.sha256': [_redirect('http://discpick.fiio.net/x/manifest.sha256')]})
        self.assertCode('E261', s, opener)

    @needs_crypto
    def test_same_host_https_redirect_is_followed(self):
        s = SyntheticSet()
        opener = FakeOpener(s.files, {'ota_v273.ok': [_redirect(BASE + 'ota_v273.ok')]})
        images, _ = self.run_prepare(s, opener)
        self.assertTrue(os.path.isfile(images.kernel))

    def test_http_404_is_not_retried(self):
        s = SyntheticSet()
        name = s.order[4]
        opener = FakeOpener(s.files, {name: [urllib.error.HTTPError(BASE + name, 404, 'x', {}, None)]})
        self.assertCode('E260', s, opener)
        self.assertEqual([u for u, _h, _t in opener.log].count(BASE + name), 1)

    @needs_crypto
    def test_server_error_is_retried(self):
        s = SyntheticSet()
        name = s.order[4]
        opener = FakeOpener(s.files, {name: [urllib.error.HTTPError(BASE + name, 503, 'x', {}, None),
                                             OSError('connection reset')]})
        images, _ = self.run_prepare(s, opener)
        self.assertTrue(os.path.isfile(images.rootfs))

    @needs_crypto
    def test_resume_fetches_only_missing_or_bad_files(self):
        s = SyntheticSet()
        set_dir = os.path.join(self.root, 'ota_v273')
        os.makedirs(set_dir)
        for name in s.order[:8]:
            with open(os.path.join(set_dir, name), 'wb') as f:
                f.write(s.files[name])
        with open(os.path.join(set_dir, s.order[3]), 'wb') as f:
            f.write(b'corrupt')
        with open(os.path.join(set_dir, s.order[9] + '.part'), 'wb') as f:
            f.write(b'stale partial')
        images, opener = self.run_prepare(s)
        self.assertEqual([u for u, _h, _t in opener.log], [BASE + n for n in [s.order[3]] + s.order[8:]])
        self.assertTrue(os.path.exists(os.path.join(set_dir, s.order[9] + '.part')))  # old fixed name: never read
        with open(os.path.join(set_dir, s.order[9] + '.part'), 'rb') as f:
            self.assertEqual(f.read(), b'stale partial')
        with open(images.rootfs, 'rb') as f:
            self.assertEqual(f.read(), s.images['rootfs.squashfs'])

    @needs_crypto
    def test_chunk_chain_leaving_the_pinned_set(self):
        def edit(hashes):
            return hashes[:1] + ['a' * 64] + hashes[2:]
        self.assertCode('E266', SyntheticSet(list_edit=edit))

    @needs_crypto
    def test_last_chunk_not_matching_its_list_entry(self):
        self.assertCode('E266', SyntheticSet(list_edit=lambda hashes: hashes[:-1] + ['a' * 64]))

    @needs_crypto
    def test_reassembled_image_not_matching_its_announced_hash(self):
        # Chunks, list, ota_update.in, manifest and pins all agree, but they announce a hash the bytes do not have.
        self.assertCode('E266', SyntheticSet(kernel_sha='c' * 64))

    @needs_crypto
    def test_update_in_not_matching_the_image_pin(self):
        def edit(images):
            (k, n, size, _h), rest = images[0], images[1:]
            return ((k, n, size, 'b' * 64),) + rest
        self.assertIn('ota_update.in', str(self.assertCode('E266', SyntheticSet(image_pin_edit=edit))))

    @needs_crypto
    def test_bad_padding_is_a_reassembly_refusal(self):
        # Pins and the signed manifest match the served bytes; only the decrypt fails (last plain byte 0).
        self.assertCode('E266', SyntheticSet(cipher_edit=lambda data: _encrypt_raw(bytes(32))))

    @needs_crypto
    def test_signed_set_missing_the_expected_chunk_name(self):
        # Same chunk count, list and digests all agree; chunk 1 is pinned and signed under another name.
        err = self.assertCode('E266', SyntheticSet(misname_chunk=1))
        self.assertIn('outside the pinned set', str(err))

    @needs_crypto
    def test_signed_traversal_manifest_name(self):
        err = self.assertCode('E265', SyntheticSet(
            manifest_edit=lambda lines: lines + ['SHA256(ota/../evil)= ' + 'c' * 64]))
        self.assertIn('malformed', str(err))

    def test_invalid_pin_name_is_refused_at_load(self):
        for bad in ('../evil', 'a/b', '.hidden', ''):
            s = SyntheticSet()
            s.pins_module.FILES = s.pins_module.FILES + ((bad, 1, 'd' * 64),)
            with self.assertRaises(BuildError) as cm:
                otaset._load(s.pins_module)
            self.assertEqual(cm.exception.code, 'E263', bad)

    def _one(self, s, opener, **kw):
        """_download of the first list file; returns (name, dest, args)."""
        name = s.order[4]
        size, sha = otaset.PINS.files[name]
        dest = os.path.join(self.root, name)
        return name, dest, (opener, name, size, sha, dest, kw.get('check', lambda: None),
                            kw.get('remaining', lambda: 5.0), time.monotonic() + 5)

    def test_overlapping_writers_use_unique_temp_files(self):
        s = SyntheticSet()
        name = s.order[4]
        seen = {}
        test = self

        class Hooked:
            fired = False

            def __call__(self, fd):
                if not Hooked.fired:
                    Hooked.fired = True
                    seen['own'] = sorted(f for f in os.listdir(self.root) if f.endswith('.part'))
                    # a second writer for the same dest fails on bad bytes, then succeeds, while ours is open
                    bad = FakeResponse(b'x' * len(s.files[name]))
                    with test.assertRaises(BuildError) as cm:
                        otaset._download(FakeOpener(s.files, {name: [bad]}), *args[1:])
                    seen['bad_code'] = cm.exception.code
                    seen['after_bad'] = sorted(f for f in os.listdir(self.root) if f.endswith('.part'))
                    otaset._download(FakeOpener(s.files), *args[1:])
                    with open(args[4], 'rb') as f:
                        seen['published'] = f.read()
                    seen['after_good'] = sorted(f for f in os.listdir(self.root) if f.endswith('.part'))

        with s.patch(), mock.patch.object(os, "fsync", Hooked()):
            Hooked.root = self.root
            opener = FakeOpener(s.files)
            _n, _d, args = self._one(s, opener)
            otaset._download(*args)
        self.assertEqual(len(seen['own']), 1)
        self.assertEqual(seen['bad_code'], 'E263')
        self.assertEqual(seen['after_bad'], seen['own'])      # the other run never touched our temp
        self.assertEqual(seen['after_good'], seen['own'])
        self.assertEqual(seen['published'], s.files[name])
        with open(args[4], 'rb') as f:
            self.assertEqual(f.read(), s.files[name])         # last publisher's verified bytes
        self.assertEqual(os.listdir(self.root), [name])

    def test_deadline_expires_during_headers(self):
        s = SyntheticSet()
        t, sleeps, budgets = [0.0], [], []

        class Slow:
            def open(self, request, timeout=None):
                budgets.append(timeout)
                t[0] += 100.0
                raise socket.timeout('timed out')

        with s.patch(), self.assertRaises(BuildError) as cm:
            otaset.fetch(os.path.join(self.root, 'set'), opener=Slow(), deadline=50.0, timeout=20.0,
                         sleep=sleeps.append, clock=lambda: t[0])
        self.assertEqual(cm.exception.code, 'E260')
        self.assertEqual(budgets, [20.0])                     # urlopen got the remaining budget, no retry after
        self.assertEqual(sleeps, [])
        self.assertEqual(os.listdir(os.path.join(self.root, 'set')), [])

    def test_retry_sleep_is_capped_at_the_remaining_budget(self):
        s = SyntheticSet()
        t, sleeps = [0.0], []

        class Flaky:
            def open(self, request, timeout=None):
                t[0] += 49.0
                raise OSError('reset')

        with s.patch(), self.assertRaises(BuildError):
            otaset.fetch(os.path.join(self.root, 'set'), opener=Flaky(), deadline=50.0,
                         sleep=sleeps.append, clock=lambda: t[0])
        self.assertTrue(all(x <= 1.0 for x in sleeps), sleeps)

    def test_deadline_expires_during_body_reads(self):
        s = SyntheticSet()
        t, timeouts = [0.0], []
        name = s.order[0]

        class Sock:
            def settimeout(self, v):
                timeouts.append(v)

        class Body(FakeResponse):
            fp = types.SimpleNamespace(raw=types.SimpleNamespace(_sock=Sock()))

            def read(self, n=-1):
                t[0] += 100.0                                   # the read itself overran the deadline
                return super().read(8)

        opener = FakeOpener(s.files, {name: [Body(s.files[name])]})
        with s.patch(), self.assertRaises(BuildError) as cm:
            otaset.fetch(os.path.join(self.root, 'set'), opener=opener, deadline=50.0, timeout=20.0,
                         sleep=lambda x: None, clock=lambda: t[0])
        self.assertEqual(cm.exception.code, 'E260')
        self.assertIn('too long', str(cm.exception))
        self.assertEqual(timeouts, [20.0])                      # the read was bounded by the budget
        self.assertEqual(os.listdir(os.path.join(self.root, 'set')), [])

    def test_malformed_redirect_url_is_e261(self):
        s = SyntheticSet()
        for bad in ('https://[bad/x', 'https://discpick.fiio.net:99999999999/x', 'http://[::1'):
            opener = FakeOpener(s.files, {'manifest.sha256': [_redirect(bad)]})
            with s.patch(), self.assertRaises(BuildError) as cm:
                otaset.fetch(os.path.join(self.root, 'set'), opener=opener, sleep=lambda x: None)
            self.assertEqual(cm.exception.code, 'E261', bad)

    def test_cleanup_failure_does_not_mask_the_original_error(self):
        s = SyntheticSet()
        with s.patch():
            _n, _d, args = self._one(s, FakeOpener(s.files))
            original = otaset.OtaSetError('cancelled', code='E268')
            with mock.patch.object(otaset.os, 'fsync', side_effect=original), \
                    mock.patch.object(otaset.os, 'unlink',
                                      side_effect=PermissionError('no')) as unlink:
                with self.assertRaises(BuildError) as cm:
                    otaset._download(*args)
            unlink.assert_called_once()
        self.assertIs(cm.exception, original)

    def test_drop_ignores_missing_and_reports_other_failures(self):
        path = os.path.join(self.root, 'x.part')
        otaset._drop(path)                                      # missing: fine
        with mock.patch.object(otaset.os, 'unlink', side_effect=PermissionError('no')):
            with self.assertRaises(BuildError) as cm:
                otaset._drop(path)
        self.assertEqual(cm.exception.code, 'E267')

    def test_cancel(self):
        s = SyntheticSet()
        self.assertCode('E268', s, cancel=lambda: True)

    def write_set(self, s, extra=b''):
        set_dir = os.path.join(self.root, 'set')
        os.makedirs(set_dir)
        for name in s.order:
            with open(os.path.join(set_dir, name), 'wb') as f:
                f.write(s.files[name] + (extra if name == s.order[-1] else b''))
        return set_dir

    @needs_crypto
    def test_assemble_refuses_an_unverified_dir(self):
        s = SyntheticSet(sign_key=_new_key())
        set_dir = self.write_set(s)
        with s.patch(), self.assertRaises(BuildError) as cm:
            otaset.assemble(set_dir, os.path.join(self.root, 'out'))
        self.assertEqual(cm.exception.code, 'E264')

    @needs_crypto
    def test_oversized_file_on_disk(self):
        s = SyntheticSet()
        set_dir = self.write_set(s, extra=b'x')
        with s.patch(), self.assertRaises(BuildError) as cm:
            otaset.verify_set(set_dir)
        self.assertEqual(cm.exception.code, 'E262')

    def test_public_api_takes_no_key_or_pins(self):
        for fn in (otaset.prepare, otaset.fetch, otaset.verify_set, otaset.assemble):
            names = set(inspect.signature(fn).parameters)
            self.assertFalse(names & {'pins', 'key', 'public_key', 'pem'}, fn.__name__)

    def test_production_pins(self):
        p = otaset.PINS
        self.assertEqual(p.version, '273')
        self.assertEqual(p.base_url, 'https://discpick.fiio.net/v273/main_os/ota_v273/')
        self.assertEqual(p.public_key_sha256, '8f6495cf75217efd2537c8373bd1772d717ea032cce90a395080a9f43d99239a')
        self.assertEqual(len(p.files), 89)
        self.assertEqual(p.files['manifest.sha256'][1],
                         '91cd4ddd4eca36337c08f893e96490010e2b3342762366e6abad7d7c5134b4d7')
        self.assertEqual([(i.name, i.size, i.sha256) for i in p.images], [
            ('xImage', 4423744, '74c021b70d2f13c15fb0b66f98fef0e26de49b179466fb448b0a21387a6c8153'),
            ('rootfs.squashfs', 81620992, 'a6d97396d265c9df9ae7fcedc23df34fd1b1f7da30f2e0100f887380007f0073')])


RESEARCH = os.environ.get('DISKOS_OTASET_RESEARCH', '')


@needs_crypto
@unittest.skipUnless(RESEARCH and os.path.isdir(RESEARCH), 'set DISKOS_OTASET_RESEARCH to a verified main_os set')
class ResearchCopyTests(unittest.TestCase):
    def test_reassembles_the_pinned_images(self):
        before = {n: os.stat(os.path.join(RESEARCH, n)).st_mtime_ns for n in os.listdir(RESEARCH)}
        with tempfile.TemporaryDirectory() as out:
            images = otaset.assemble(RESEARCH, out)
            got = []
            for path in (images.kernel, images.rootfs):
                digest = hashlib.sha256()
                with open(path, 'rb') as f:
                    for block in iter(lambda: f.read(1 << 20), b''):
                        digest.update(block)
                got.append((os.path.getsize(path), digest.hexdigest()))
        self.assertEqual(got, [
            (4423744, '74c021b70d2f13c15fb0b66f98fef0e26de49b179466fb448b0a21387a6c8153'),
            (81620992, 'a6d97396d265c9df9ae7fcedc23df34fd1b1f7da30f2e0100f887380007f0073')])
        self.assertEqual(before, {n: os.stat(os.path.join(RESEARCH, n)).st_mtime_ns for n in os.listdir(RESEARCH)})


if __name__ == '__main__':
    unittest.main()
