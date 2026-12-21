# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
"""S97 retained-bundle verification under the pinned firmware's real BusyBox ash.

Private paths replace production paths; the complete shipped supervisor and worker run.
Signed ELF fixtures use host OpenSSL. Firmware applets execute through qemu with the
same hybrid loader-prefix arrangement as test_boot_select (not a chroot).
"""
import hashlib
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_boot_select import FW_ROOT, QEMU, _have_fw_ash

ROOT = Path(__file__).resolve().parents[1]
PAYLOAD = ROOT / 'payload'


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


class BootEnv:
    def __init__(self):
        self.temp = tempfile.TemporaryDirectory(prefix='ota-boot-')
        self.root = Path(self.temp.name)
        self.data = self.root / 'data'
        self.data.mkdir()
        self.upd = self.data / 'updates'
        self.upd.mkdir()
        self.ro = self.root / 'ota'
        self.ro.mkdir()
        self.tmp = self.root / 'tmp'
        self.tmp.mkdir()
        self.bin = self.root / 'bin'
        self.bin.mkdir()
        self.witness = self.root / 'fault-ran'
        self.fault = self.root / 'fault'
        self.ash = self.root / 'ash'
        self.ash.write_text('#!/bin/sh\nexec ' + ' '.join(map(shlex.quote,
                            [QEMU, '-L', str(FW_ROOT), str(FW_ROOT / 'bin/busybox'), 'sh'])) + ' "$@"\n')
        self.ash.chmod(0o755)
        for applet in ('mkdir', 'chmod', 'cp', 'rm', 'mv', 'cat', 'df', 'mktemp'):
            command = ' '.join(map(shlex.quote, [QEMU, '-L', str(FW_ROOT),
                                                str(FW_ROOT / 'bin/busybox'), applet]))
            inject = ''
            if applet in ('mkdir', 'chmod', 'cp'):
                # Affect only verifier staging, never installation or the test harness.
                arg = '$1' if applet != 'chmod' else '$2'
                pattern = (f'{self.tmp}/.diskos_ota.*' if applet != 'cp'
                           else f'{self.upd}/*/keyauthz')
                inject = (f'if [ "$(cat {self.fault} 2>/dev/null)" = {applet} ]; then\n'
                          f' case "{arg}" in {pattern}) echo {applet} >> {self.witness}; exit 1;; esac\nfi\n')
            p = self.bin / applet
            p.write_text('#!/bin/sh\n' + inject + f'exec {command} "$@"\n')
            p.chmod(0o755)
        (self.bin / 'sync').write_text('#!/bin/sh\nexit 0\n')
        (self.bin / 'sync').chmod(0o755)
        self.helper = self.root / 'flashstate'
        self.helper.write_text('#!/bin/sh\nexit 0\n')
        self.helper.chmod(0o755)
        self.rec = self.root / 'boot_select'
        self.rec.write_text('diskos\n')
        self.env = dict(os.environ, PATH=f'{self.bin}:{os.environ["PATH"]}',
                        DISKOS_BOOT_SELECT=str(self.rec), DISKOS_SELECTED=str(PAYLOAD / 'diskos-selected'))
        self.verifier = self.ro / 'diskos-verify.sh'
        self.restore_verifier()
        self.key = self.root / 'key.pem'
        self.openssl('ecparam', '-name', 'prime256v1', '-genkey', '-noout', '-out', self.key)
        self.openssl('pkey', '-in', self.key, '-pubout', '-out', self.ro / 'root.pub.pem')
        (self.ro / 'epochs').write_text('MIN_KEY_EPOCH=1\nMIN_UI_EPOCH=1\n')
        self.embedded = self.root / 'embedded'
        self.embedded.write_bytes(self.elf(b'flashed'))
        self.man = self.root / 'manifest'
        self.man.write_text(f'SHA256={digest(self.embedded)}\nSIZE={self.embedded.stat().st_size}\n')
        text = (PAYLOAD / 'S97diskos_install').read_text()
        # Expand production /tmp before inserting fixture paths that may start with /tmp.
        for old, new in (('/tmp/', str(self.tmp) + '/'),
                         ('/opt/diskos/bin/diskos-flashstate', self.helper),
                         ('/opt/diskos/mq_ui', self.embedded), ('/usr/data', self.data),
                         ('/etc/diskos_manifest', self.man), ('/etc/diskos-ota', self.ro),
                         ('/bin/sh', self.ash)):
            text = text.replace(old, str(new))
        self.script = self.root / 'S97'
        self.script.write_text(text)
        self.script.chmod(0o755)

    @staticmethod
    def elf(tag):
        data = bytearray(128)
        data[:6] = b'\x7fELF\x01\x01'
        data[18:20] = b'\x08\x00'
        return bytes(data) + tag

    def openssl(self, *args):
        subprocess.run(['openssl', *map(str, args)], check=True, capture_output=True, timeout=10)

    def restore_verifier(self):
        self.verifier.write_bytes((PAYLOAD / 'diskos-verify.sh').read_bytes())

    def bundle(self, name, epoch=2):
        d = self.upd / name
        d.mkdir()
        (d / 'mq_ui').write_bytes(self.elf(name.encode()))
        shutil.copyfile(self.ro / 'root.pub.pem', d / 'leafpub.pem')
        (d / 'keyauthz').write_text('diskos-keyauthz-v1\nkeyid=test\nkeyepoch=1\nrole=tier-a\n'
                                   f'pubkey_sha256={digest(d / "leafpub.pem")}\n')
        (d / 'update.manifest').write_text('diskos-update-v1\ncomponent=mq_ui\n'
                                          f'epoch={epoch}\nversion={name}\nsize={(d / "mq_ui").stat().st_size}\n'
                                          f'sha256={digest(d / "mq_ui")}\nchannel=stable\n')
        for name in ('keyauthz', 'update.manifest'):
            self.openssl('dgst', '-sha256', '-sign', self.key, '-out', d / (name + '.sig'), d / name)
        if d.name == 'active':
            (self.upd / 'trial').write_text(f'boots=0\nsha256={digest(d / "mq_ui")}\n')
        if d.name == 'pending':
            (d / 'ready').touch()
        return d

    def run(self, *, ready=True):
        for name in ('.diskos_ready', '.diskos_run'):
            (self.tmp / name).unlink(missing_ok=True)
        r = subprocess.run([str(self.script), 'start'], env=self.env, capture_output=True, text=True, timeout=30)
        if r.returncode:
            raise AssertionError((r.returncode, r.stdout, r.stderr, self.log()))
        if (self.tmp / '.diskos_ready').is_file() != ready:
            raise AssertionError(('unexpected S98 readiness', ready, r.stderr, self.log()))
        if ready:
            return (self.data / 'mq_ui').read_bytes()

    def log(self):
        p = self.data / 'diskos_install.log'
        return p.read_text() if p.exists() else ''

    def close(self):
        self.temp.cleanup()


@unittest.skipUnless(_have_fw_ash() and shutil.which('openssl'), 'needs pinned firmware BusyBox, qemu and OpenSSL')
class RetainedBundleTests(unittest.TestCase):
    def make(self):
        e = BootEnv()
        self.addCleanup(e.close)
        return e

    def retry(self, fault, kind, previous=False):
        e = self.make()
        d = e.bundle(kind)
        want = (d / 'mq_ui').read_bytes()
        before = {p.name: p.read_bytes() for p in d.iterdir()}
        trial = (e.upd / 'trial').read_bytes() if kind == 'active' else None
        if previous:
            prev = e.bundle('good.prev', epoch=1)
            fallback = (prev / 'mq_ui').read_bytes()
        else:
            fallback = e.embedded.read_bytes()
        e.fault.write_text(fault)
        if fault == 'exec':
            e.verifier.write_text(f'echo exec >> {e.witness}\nexec /diskos-no-such-verifier\n')
        self.assertEqual(e.run(), fallback, e.log())
        self.assertTrue(e.witness.is_file(), 'fault path never ran')
        self.assertTrue(d.is_dir(), e.log())
        self.assertEqual({p.name: p.read_bytes() for p in d.iterdir()}, before, e.log())
        if trial is not None:
            self.assertEqual((e.upd / 'trial').read_bytes(), trial, e.log())
        self.assertIn('retry', e.log())
        self.assertNotIn('ROLLBACK', e.log())
        e.fault.unlink()
        e.restore_verifier()
        self.assertEqual(e.run(), want, e.log())
        self.assertIn('ota: selected', e.log())

    def test_tmp_creation_failure_keeps_good_and_trial(self):
        for kind in ('good', 'active'):
            with self.subTest(kind=kind): self.retry('mkdir', kind)

    def test_copy_failure_keeps_good_and_trial(self):
        for kind in ('good', 'active'):
            with self.subTest(kind=kind): self.retry('cp', kind)

    def test_verifier_exec_failure_keeps_good_and_trial(self):
        for kind in ('good', 'active'):
            with self.subTest(kind=kind): self.retry('exec', kind)

    def test_tmp_chmod_failure_keeps_good_and_trial(self):
        for kind in ('good', 'active'):
            with self.subTest(kind=kind): self.retry('chmod', kind)

    def test_pending_retries_instead_of_removal(self):
        for fault in ('mkdir', 'cp', 'exec'):
            with self.subTest(fault=fault): self.retry(fault, 'pending')

    def test_other_verified_bundle_is_fallback_without_replacing_good(self):
        # Fail only good's copy, allowing good.prev to verify in the same boot.
        e = self.make()
        good = e.bundle('good')
        prev = e.bundle('good.prev', epoch=1)
        cp = e.bin / 'cp'
        cp.write_text(cp.read_text().replace(f'{e.upd}/*/keyauthz', f'{good}/keyauthz'))
        e.fault.write_text('cp')
        self.assertEqual(e.run(), (prev / 'mq_ui').read_bytes(), e.log())
        self.assertTrue(good.is_dir())
        self.assertTrue(prev.is_dir())
        e.fault.unlink()
        self.assertEqual(e.run(), (good / 'mq_ui').read_bytes(), e.log())

    def test_incomplete_crashloop_verification_preserves_trial_proof(self):
        e = self.make()
        active = e.bundle('active')
        (e.upd / 'trial.crashed').touch()
        (e.upd / 'revert').write_text(f'SHA256={digest(active / "mq_ui")}\n')
        trial = (e.upd / 'trial').read_bytes()
        e.fault.write_text('cp')
        self.assertEqual(e.run(), e.embedded.read_bytes(), e.log())
        self.assertTrue(active.is_dir())
        self.assertTrue((e.upd / 'trial.crashed').is_file())
        self.assertTrue((e.upd / 'revert').is_file())
        self.assertEqual((e.upd / 'trial').read_bytes(), trial)
        e.fault.unlink()
        e.run()
        self.assertFalse(active.exists())
        self.assertIn('ROLLBACK (crashloop)', e.log())

    def test_invalid_bundles_are_still_removed_or_rolled_back(self):
        for kind in ('good', 'active', 'pending'):
            with self.subTest(kind=kind):
                e = self.make()
                d = e.bundle(kind)
                (d / 'mq_ui').write_bytes(e.elf(b'bad-content'))
                self.assertEqual(e.run(), e.embedded.read_bytes(), e.log())
                self.assertFalse(d.exists(), e.log())
                if kind == 'active':
                    self.assertFalse((e.upd / 'trial').exists())
                    self.assertIn('ROLLBACK (verify)', e.log())

    def test_previous_bundle_incomplete_after_invalid_good_is_kept(self):
        e = self.make()
        good = e.bundle('good')
        prev = e.bundle('good.prev')
        (good / 'mq_ui').write_bytes(b'bad')
        # First verification completes and rejects; fail the restored previous copy.
        cp = e.bin / 'cp'
        cp.write_text('#!/bin/sh\n'
                      f'if [ "$1" = {good}/keyauthz ] && [ ! -e {e.root}/seen ]; then\n'
                      f' touch {e.root}/seen\nelif [ "$1" = {good}/keyauthz ]; then\n'
                      ' exit 1\nfi\nexec /bin/cp "$@"\n')
        self.assertEqual(e.run(), e.embedded.read_bytes(), e.log())
        self.assertTrue(good.is_dir(), e.log())
        self.assertFalse(prev.exists())
        cp.write_text('#!/bin/sh\nexec /bin/cp "$@"\n')
        self.assertEqual(e.run(), (good / 'mq_ui').read_bytes(), e.log())

    def test_verifier_internal_exec_and_read_errors_are_retryable(self):
        for fault in ('openssl', 'hash', 'read'):
            with self.subTest(fault=fault):
                e = self.make()
                good = e.bundle('good')
                before = (good / 'mq_ui').read_bytes()
                text = e.verifier.read_text()
                shim = e.root / 'failed-tool'
                shim.write_text(f'#!/bin/sh\necho {fault} >> {e.witness}\nexit 127\n')
                shim.chmod(0o755)
                if fault == 'openssl':
                    text = text.replace('OPENSSL=/usr/bin/openssl', f'OPENSSL={shim}')
                elif fault == 'hash':
                    text = text.replace('sha256sum "$1"', f'{shim} "$1"')
                else:
                    text = text.replace('wc -c < "$1"', f'{shim} < "$1"')
                e.verifier.write_text(text)
                self.assertEqual(e.run(), e.embedded.read_bytes(), e.log())
                self.assertTrue(e.witness.is_file())
                self.assertTrue(good.is_dir(), e.log())
                self.assertEqual((good / 'mq_ui').read_bytes(), before)
                self.assertIn('retry', e.log())
                e.restore_verifier()
                self.assertEqual(e.run(), before, e.log())

    def test_invalid_signature_and_nul_text_still_reject(self):
        for fault in ('signature', 'nul'):
            with self.subTest(fault=fault):
                e = self.make()
                good = e.bundle('good')
                man = good / 'update.manifest'
                if fault == 'signature':
                    man.write_bytes(man.read_bytes().replace(b'channel=stable', b'channel=broken'))
                else:
                    man.write_bytes(man.read_bytes() + b'\x00')
                self.assertEqual(e.run(), e.embedded.read_bytes(), e.log())
                self.assertFalse(good.exists(), e.log())

    def test_missing_verifier_preserves_bundles_and_retries(self):
        e = self.make()
        good = e.bundle('good')
        e.verifier.unlink()
        self.assertEqual(e.run(), e.embedded.read_bytes(), e.log())
        self.assertTrue(good.is_dir())
        self.assertIn('retry', e.log())
        e.restore_verifier()
        self.assertEqual(e.run(), (good / 'mq_ui').read_bytes(), e.log())

    def test_staging_and_rename_preserve_hardlinked_bundle(self):
        e = self.make()
        good = e.bundle('good')
        original = (good / 'mq_ui').read_bytes()
        self.stage_copy_fault(e, 'unexpected install copy')
        self.assertEqual(e.run(), original, e.log())
        self.assertFalse(e.witness.exists(), e.log())
        live = e.data / 'mq_ui'
        self.assertTrue(os.path.samefile(live, good / 'mq_ui'))
        staged = e.data / 'mq_ui.new'
        staged.write_bytes(e.elf(b'deployment'))
        os.replace(staged, live)
        self.assertEqual((good / 'mq_ui').read_bytes(), original)
        self.assertFalse(os.path.samefile(live, good / 'mq_ui'))
        self.assertEqual(e.run(), original, e.log())
        self.assertFalse(e.witness.exists(), e.log())

    def test_firmware_copy_reclaims_on_real_enospc(self):
        for tool in ('unshare', 'mount', 'dd', 'cmp', 'readlink'):
            if not shutil.which(tool):
                self.skipTest(f'real ENOSPC test needs {tool}')
        ns = ['unshare', '-m' if os.geteuid() == 0 else '-Urm',
              '--pid', '--kill-child', '--']

        e = self.make()
        ui = e.elf(b'x' * (768 * 1024 - 128))
        e.embedded.write_bytes(ui)
        e.man.write_text(f'SHA256={digest(e.embedded)}\nSIZE={len(ui)}\n')

        # Count staging attempts outside the full filesystem. Delegate every copy.
        cp = e.bin / 'cp'
        cp.write_text('#!/bin/sh\n'
                      f'if [ "$2" = {shlex.quote(str(e.data / ".mq_ui.tmp"))} ]; then\n'
                      f'    echo copy >> {shlex.quote(str(e.witness))}\n'
                      'fi\n' + cp.read_text().removeprefix('#!/bin/sh\n'))
        setup_done = e.root / 'enospc-setup-done'
        # The PID namespace also contains the worker that S97 launches with setsid.
        cmd = ns + ['/bin/sh', '-ec', '''
            "$4" -c ':' || { echo 'cannot run firmware BusyBox ash under qemu in namespace' >&2; exit 1; }
            mount -t tmpfs -o size=1m tmpfs "$1"
            dd if=/dev/zero of="$1/mq_ui" bs=1024 count=768
            : > "$5"
            "$2" start
            cmp "$3" "$1/mq_ui"
            test "$(readlink "$1/mq_player")" = "$1/mq_ui"
            test ! -e "$1/mq_ui.rejected"
            test ! -L "$1/mq_ui.rejected"
            test ! -e "$1/.mq_ui.tmp"
            test ! -L "$1/.mq_ui.tmp"
        ''', 'sh', str(e.data), str(e.script), str(e.embedded), str(e.ash), str(setup_done)]
        try:
            run = subprocess.run(cmd, env=e.env, capture_output=True, text=True, timeout=40)
        except OSError as exc:
            self.skipTest(f'cannot launch ENOSPC namespace: {exc}')
        except subprocess.TimeoutExpired:
            if not setup_done.is_file():
                self.skipTest('ENOSPC namespace setup timed out')
            raise
        if not setup_done.is_file():
            self.skipTest(f'ENOSPC namespace setup failed (rc={run.returncode}): {run.stderr.strip()}')
        reports = [p.read_text() for p in e.tmp.glob('diskos-stage.*')]
        self.assertEqual(run.returncode, 0, (run.stderr, reports))
        self.assertTrue((e.tmp / '.diskos_ready').is_file())
        self.assertEqual(e.witness.read_text().splitlines(), ['copy', 'copy'])
        self.assertEqual(len(reports), 1)
        prefix, diagnostic = reports[0].rstrip().split(' KiB): ', 1)
        available = int(prefix.split('available before copy=')[1])
        self.assertGreater(available, 0)
        self.assertLessEqual(available, 256)
        self.assertTrue(diagnostic.endswith(': No space left on device'), diagnostic)

    def stage_copy_fault(self, e, diagnostic, *, only_until_reclaimed=False):
        cp = e.bin / 'cp'
        condition = (f' && [ -f {shlex.quote(str(e.data / "mq_ui.rejected"))} ]'
                     if only_until_reclaimed else '')
        cp.write_text('#!/bin/sh\n'
                      f'if [ "$2" = {shlex.quote(str(e.data / ".mq_ui.tmp"))} ]; then\n'
                      f'    echo copy >> {shlex.quote(str(e.witness))}\n'
                      f'    if [ ! -e "$2" ]{condition}; then\n'
                      '        printf partial > "$2"\n'
                      f'        echo {shlex.quote("cp: write error: " + diagnostic)} >&2\n'
                      '        exit 1\n'
                      '    fi\n'
                      '    [ ! -e "$2" ] || exit 2\n'
                      'fi\n' + cp.read_text().removeprefix('#!/bin/sh\n'))

    def good_copy_repair(self):
        e = self.make()
        good = e.bundle('good')
        (e.data / 'mq_ui').write_bytes(b'old-unverified-build')
        (e.data / 'mq_player').symlink_to(e.data / 'mq_ui')
        (e.data / 'song.db').write_bytes(b'library')
        (e.upd / 'private').write_bytes(b'keep')
        # Fail only the stage hard link, leaving symlink publication available.
        ln = e.bin / 'ln'
        ln.write_text('#!/bin/sh\n'
                      f'[ "$2" != {shlex.quote(str(e.data / ".mq_ui.tmp"))} ] || exit 1\n'
                      'exec /bin/ln "$@"\n')
        ln.chmod(0o755)
        return e, good

    def assert_repair_state(self, e, good, before, attempts):
        self.assertEqual(e.witness.read_text().splitlines(), ['copy'] * attempts, e.log())
        self.assertEqual({p.name: p.read_bytes() for p in good.iterdir()}, before)
        self.assertEqual((e.data / 'song.db').read_bytes(), b'library')
        self.assertEqual((e.upd / 'private').read_bytes(), b'keep')
        self.assertFalse((e.data / '.mq_ui.tmp').exists())

    def test_good_copy_retries_once_after_reclaim(self):
        e, good = self.good_copy_repair()
        before = {p.name: p.read_bytes() for p in good.iterdir()}
        self.stage_copy_fault(e, 'No space left on device', only_until_reclaimed=True)
        self.assertEqual(e.run(), before['mq_ui'], e.log())
        self.assert_repair_state(e, good, before, 2)
        self.assertFalse(os.path.samefile(e.data / 'mq_ui', good / 'mq_ui'))
        self.assertEqual((e.data / 'mq_player').readlink(), e.data / 'mq_ui')
        self.assertFalse((e.data / 'mq_ui.rejected').exists())

    def test_second_enospc_selects_stock_and_preserves_bundle(self):
        e, good = self.good_copy_repair()
        before = {p.name: p.read_bytes() for p in good.iterdir()}
        self.stage_copy_fault(e, 'No space left on device')
        e.run(ready=False)
        self.assertIn('final outcome -> stock UI will run', e.log())
        self.assert_repair_state(e, good, before, 2)
        self.assertFalse((e.data / 'mq_ui.rejected').exists())
        self.assertFalse((e.data / 'mq_ui').exists())
        self.assertFalse((e.data / 'mq_player').is_symlink())
        self.assertEqual(len(list(e.tmp.glob('diskos-stage.*'))), 2)

    def test_unrecognized_copy_error_preserves_quarantine_and_selects_stock(self):
        e, good = self.good_copy_repair()
        before = {p.name: p.read_bytes() for p in good.iterdir()}
        self.stage_copy_fault(e, 'Input/output error')
        e.run(ready=False)
        self.assertIn('final outcome -> stock UI will run', e.log())
        self.assert_repair_state(e, good, before, 1)
        self.assertEqual((e.data / 'mq_ui.rejected').read_bytes(), b'old-unverified-build')
        self.assertFalse((e.data / 'mq_ui').exists())
        self.assertFalse((e.data / 'mq_player').is_symlink())
        self.assertIn('cp: write error: Input/output error', e.log())

    def test_active_incomplete_uses_flashed_without_counting_trial(self):
        e = self.make()
        active = e.bundle('active')
        good = e.bundle('good', epoch=1)
        trial = (e.upd / 'trial').read_bytes()
        cp = e.bin / 'cp'
        cp.write_text(cp.read_text().replace(f'{e.upd}/*/keyauthz', f'{active}/keyauthz'))
        e.fault.write_text('cp')
        self.assertEqual(e.run(), e.embedded.read_bytes(), e.log())
        self.assertFalse((e.tmp / '.diskos_run').exists(), 'flashed path must bypass launcher proof clearing')
        self.assertEqual((e.upd / 'trial').read_bytes(), trial)
        self.assertTrue(active.is_dir())
        e.fault.unlink()
        self.assertEqual(e.run(), (active / 'mq_ui').read_bytes(), e.log())

    def test_healthy_promotion_keeps_previous_until_later_verification(self):
        e = self.make()
        active = e.bundle('active', epoch=3)
        good = e.bundle('good', epoch=2)
        previous_bytes = (good / 'mq_ui').read_bytes()
        want = (active / 'mq_ui').read_bytes()
        proof = f'SHA256={digest(active / "mq_ui")}\n'
        (e.upd / 'healthy').write_text(proof)
        (e.upd / 'trial.launched').write_text(proof)
        e.fault.write_text('cp')
        self.assertEqual(e.run(), e.embedded.read_bytes(), e.log())
        self.assertEqual((e.upd / 'trial.launched').read_text(), proof)
        self.assertEqual((e.upd / 'healthy').read_text(), proof)
        e.fault.unlink()
        self.assertEqual(e.run(), want, e.log())
        self.assertFalse(active.exists())
        self.assertEqual((e.upd / 'good.prev/mq_ui').read_bytes(), previous_bytes)
        # Both copies survive a later boot whose verification cannot complete.
        e.fault.write_text('cp')
        self.assertEqual(e.run(), e.embedded.read_bytes(), e.log())
        self.assertTrue(good.is_dir())
        self.assertEqual((e.upd / 'good.prev/mq_ui').read_bytes(), previous_bytes)
        e.fault.unlink()
        self.assertEqual(e.run(), want, e.log())
        self.assertFalse((e.upd / 'good.prev').exists())

    def test_unclassified_verifier_exit_is_retryable(self):
        for status in (1, 124):
            with self.subTest(status=status):
                e = self.make()
                good = e.bundle('good')
                e.verifier.write_text(f'echo unclassified >> {e.witness}\nexit {status}\n')
                self.assertEqual(e.run(), e.embedded.read_bytes(), e.log())
                self.assertTrue(e.witness.is_file())
                self.assertTrue(good.is_dir(), e.log())
                self.assertIn('retry', e.log())
                e.restore_verifier()
                self.assertEqual(e.run(), (good / 'mq_ui').read_bytes(), e.log())


class KeyTypeTests(unittest.TestCase):
    """The verifier accepts only ECDSA P-256 keys (named curve, uncompressed point), for the root key and for the
    leaf key. Each case runs the shipped verifier directly under the host shell and openssl and, when the pinned
    firmware is present, under that firmware's own BusyBox ash, applets and openssl (qemu). Keys are throwaway."""

    APPLETS = ('wc', 'tr', 'grep', 'head', 'sha256sum', 'cut', 'od')

    @classmethod
    def setUpClass(cls):
        if not shutil.which('openssl'):
            raise unittest.SkipTest('needs host OpenSSL to make keys and signatures')
        cls.temp = tempfile.TemporaryDirectory(prefix='ota-keytype-')
        cls.root = Path(cls.temp.name)
        cls.shells = {'host': (['/bin/sh'], 'openssl', os.environ['PATH'])}
        if _have_fw_ash() and (FW_ROOT / 'usr/bin/openssl').is_file():
            fw = cls.root / 'fw'
            fw.mkdir()
            run = [QEMU, '-L', str(FW_ROOT)]
            for name, target in [(a, [str(FW_ROOT / 'bin/busybox'), a]) for a in cls.APPLETS] + \
                                [('openssl', [str(FW_ROOT / 'usr/bin/openssl')])]:
                p = fw / name
                p.write_text('#!/bin/sh\nexec ' + ' '.join(map(shlex.quote, run + target)) + ' "$@"\n')
                p.chmod(0o755)
            cls.shells['fw'] = (run + [str(FW_ROOT / 'bin/busybox'), 'sh'], str(fw / 'openssl'),
                                f'{fw}:{os.environ["PATH"]}')
        cls.keys = {}
        gen = {'p256': ['ecparam', '-name', 'prime256v1', '-genkey', '-noout'],
               'p384': ['ecparam', '-name', 'secp384r1', '-genkey', '-noout'],
               'secp256k1': ['ecparam', '-name', 'secp256k1', '-genkey', '-noout'],
               'p256-explicit': ['ecparam', '-name', 'prime256v1', '-param_enc', 'explicit', '-genkey', '-noout'],
               'rsa': ['genpkey', '-algorithm', 'RSA', '-pkeyopt', 'rsa_keygen_bits:2048'],
               'ed25519': ['genpkey', '-algorithm', 'ED25519']}
        for name, args in gen.items():
            key, pub = cls.root / f'{name}.key', cls.root / f'{name}.pem'
            cls.openssl(*args, '-out', key)
            cls.openssl('pkey', '-in', key, '-pubout', '-out', pub)
            cls.keys[name] = (key, pub)
        # The same P-256 key with its point in compressed form: P-256, but not the encoding releases use.
        cpub = cls.root / 'p256-compressed.pem'
        cls.openssl('ec', '-in', cls.keys['p256'][0], '-pubout', '-conv_form', 'compressed', '-out', cpub)
        cls.keys['p256-compressed'] = (cls.keys['p256'][0], cpub)
        crlf = cls.root / 'p256-crlf.pem'
        crlf.write_bytes(cls.keys['p256'][1].read_bytes().replace(b'\n', b'\r\n'))
        cls.keys['p256-crlf'] = (cls.keys['p256'][0], crlf)
        cls.n = 0

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    @staticmethod
    def openssl(*args):
        subprocess.run(['openssl', *map(str, args)], check=True, capture_output=True, timeout=60)

    @classmethod
    def sign(cls, key, data, out):
        if key == cls.keys['ed25519'][0]:
            # The key check refuses before any signature is checked; this signature is a P-256 one over the
            # same bytes, so only the key type is wrong.
            key = cls.keys['p256'][0]
        cls.openssl('dgst', '-sha256', '-sign', key, '-out', out, data)

    def verify(self, shell, root='p256', leaf='p256'):
        """Sign a complete chain (root key -> keyauthz -> leaf key -> manifest -> ELF) and run the verifier."""
        argv, ossl, path = self.shells[shell]
        type(self).n += 1
        d = self.root / f'case{self.n}'
        d.mkdir()
        ui = d / 'mq_ui'
        data = bytearray(128)
        data[:6] = b'\x7fELF\x01\x01'
        data[18:20] = b'\x08\x00'
        ui.write_bytes(bytes(data) + f'{root}/{leaf}'.encode())
        b = d / 'bundle'
        b.mkdir()
        shutil.copyfile(self.keys[leaf][1], b / 'leafpub.pem')
        (b / 'keyauthz').write_text('diskos-keyauthz-v1\nkeyid=test\nkeyepoch=1\nrole=tier-a\n'
                                    f'pubkey_sha256={digest(b / "leafpub.pem")}\n')
        (b / 'update.manifest').write_text('diskos-update-v1\ncomponent=mq_ui\nepoch=2\nversion=keytype\n'
                                           f'size={ui.stat().st_size}\nsha256={digest(ui)}\nchannel=stable\n')
        self.sign(self.keys[root][0], b / 'keyauthz', b / 'keyauthz.sig')
        self.sign(self.keys[leaf][0], b / 'update.manifest', b / 'update.manifest.sig')
        verifier = d / 'diskos-verify.sh'
        text = (PAYLOAD / 'diskos-verify.sh').read_text()
        self.assertIn('OPENSSL=/usr/bin/openssl\n', text)
        verifier.write_text(text.replace('OPENSSL=/usr/bin/openssl\n', f'OPENSSL={shlex.quote(ossl)}\n', 1))
        r = subprocess.run(argv + [str(verifier), str(self.keys[root][1]), '1', '1', str(b), str(ui)],
                           env=dict(os.environ, PATH=path), capture_output=True, text=True, timeout=120)
        return r.returncode, r.stdout.strip(), r.stderr.strip()

    def assertRejected(self, result, message):
        self.assertEqual(result[:1], (1,), result)
        self.assertEqual(result[2], 'REJECT: ' + message, result)

    def test_p256_root_and_leaf_accepted(self):
        for shell in self.shells:
            for root, leaf in (('p256', 'p256'), ('p256-crlf', 'p256'), ('p256', 'p256-crlf')):
                with self.subTest(shell=shell, root=root, leaf=leaf):
                    rc, out, err = self.verify(shell, root, leaf)
                    self.assertEqual((rc, err), (0, ''), (out, err))
                    self.assertTrue(out.startswith('OK component=mq_ui version=keytype '), out)

    def test_p384_root_rejected(self):
        for shell in self.shells:
            with self.subTest(shell=shell):
                self.assertRejected(self.verify(shell, root='p384'), 'authz: root key is not ECDSA P-256')

    def test_p384_leaf_rejected(self):
        for shell in self.shells:
            with self.subTest(shell=shell):
                self.assertRejected(self.verify(shell, leaf='p384'), 'manifest: leaf key is not ECDSA P-256')

    def test_other_key_types_and_encodings_rejected(self):
        for shell in self.shells:
            for kind in ('secp256k1', 'rsa', 'ed25519', 'p256-compressed', 'p256-explicit'):
                with self.subTest(shell=shell, root=kind):
                    self.assertRejected(self.verify(shell, root=kind), 'authz: root key is not ECDSA P-256')
                with self.subTest(shell=shell, leaf=kind):
                    self.assertRejected(self.verify(shell, leaf=kind), 'manifest: leaf key is not ECDSA P-256')
