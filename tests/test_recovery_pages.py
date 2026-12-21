# SPDX-License-Identifier: GPL-3.0-or-later
"""Unreadable pages in the recovery rootfs (GitHub #40).

The writer surveys uncorrectable recovery-rootfs pages (0xDEAD0013, F212). The host offers to continue only when a fresh
production readback proves everything else matched FiiO's firmware exactly; the user confirms exactly those pages; a
second run with a schema-2 plan checks everything again. The writer itself runs in the dev repo's simulator test
(tests/release/test_release_113.py test_ab_writer_base_gate); here: the readback rules, the flasher's logs and kept
readback, the service flow and its backup handling, the CLI answer rule, the Windows child's plan admission and the
recovery reference from the firmware zip.
"""
import contextlib
import hashlib
import io
import os
import struct
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from diskos_installer import basegate, bundle, flash_child, flasher, gui, imagebuild, service, state  # noqa: E402
from diskos_installer.errors import DEVICE_RESULT_CODES  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
PAGE = 2048
RR0 = 1168 * 64                      # first physical page of the recovery rootfs
RR_LEN = 64 * PAGE                   # a 128 KiB test recovery rootfs (64 pages)
REF = bytes((i * 7 + 3) & 0xFF for i in range(RR_LEN))
KERNEL, RKERNEL = b'K' * 4096, b'R' * 8192
SIM = {'id': 'sim-base', 'name': 'V9.99 (sim)',
       'main_kernel': (len(KERNEL), hashlib.sha256(KERNEL).hexdigest()),
       'recovery_kernel': (len(RKERNEL), hashlib.sha256(RKERNEL).hexdigest()),
       'recovery_rootfs': (RR_LEN, hashlib.sha256(REF).hexdigest())}


def catalogue():
    return mock.patch.dict(basegate.CATALOGUE, {'sim': SIM})


def zeroed(ref, pages):
    b = bytearray(ref)
    for p in pages:
        b[p * PAGE:(p + 1) * PAGE] = bytes(PAGE)
    return bytes(b)


def survey_readback(pages, image_sha, phys=None, count=None, ref=REF, result=0xDEAD0013, gate=None, magic=0x4006E006,
                    done=0x55555555, erase=0, variant=1, schema=1, kernel=KERNEL, rr_len=RR_LEN, bads=(),
                    recovered=0, digest_pages=None):
    """A writer readback reporting a recovery-rootfs survey. The survey digest is computed here independently of
    basegate (the ref with the pages zeroed); the simulator test cross-checks it against the real writer."""
    w = [0] * 256
    w[0], w[9], w[16], w[128] = magic, done, result, result if gate is None else gate
    w[172], w[173], w[174] = erase, variant, schema
    w[162] = 0xFFFFFFFF

    def put(at, hexdigest):
        for i in range(8):
            w[at + i] = int(hexdigest[8 * i:8 * i + 8], 16)
    put(163, image_sha)
    for i, (n, data) in enumerate(((len(kernel), kernel), (len(RKERNEL), RKERNEL), (rr_len, zeroed(ref, pages if digest_pages is None else digest_pages)))):
        w[131 + 10 * i] = n
        put(132 + 10 * i, hashlib.sha256(data).hexdigest())
    w[131 + 29] = len(bads)
    for i, b in enumerate(bads[:8]):
        w[200 + 16 + i] = b
    phys = phys if phys is not None else [RR0 + p for p in pages]
    w[224] = len(pages) if count is None else count
    w[225] = recovered
    for i, (lg, ph) in enumerate(list(zip(pages, phys))[:8]):
        w[226 + 2 * i], w[227 + 2 * i] = lg, ph
    return struct.pack('<256I', *w)


class Workdir(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.ref = self.dir / 'ref.squashfs'
        self.ref.write_bytes(REF)
        self.image = self.dir / 'image.bin'
        self.image.write_bytes(b'hsqs' + bytes(4092))
        self.image_sha = hashlib.sha256(self.image.read_bytes()).hexdigest()
        self.cat = catalogue()
        self.cat.start()

    def tearDown(self):
        self.cat.stop()
        self.tmp.cleanup()

    def offer(self, raw, ref=None, image_sha=None):
        return basegate.survey_offer(raw, 'sim', image_sha or self.image_sha, str(ref or self.ref))


class OfferConditions(Workdir):
    """Conditions: the offer appears only when every condition holds; one negative control per condition."""

    def test_offer_when_everything_else_matches(self):
        self.assertEqual(self.offer(survey_readback([5], self.image_sha)), ([5], None))
        eight = [1, 2, 9, 10, 20, 40, 62, 63]
        self.assertEqual(self.offer(survey_readback(eight, self.image_sha)), (eight, None))
        # a bad first block: logical page 5 lives in block 1169
        self.assertEqual(self.offer(survey_readback([5], self.image_sha, phys=[1169 * 64 + 5], bads=(1168,))),
                         ([5], None))

    def test_negative_controls(self):
        sha = self.image_sha
        other = bytearray(REF); other[9 * PAGE + 1] ^= 1
        cases = {
            'a readable mismatch outside the listed page': survey_readback([5], sha, ref=bytes(other)),
            'nine pages': survey_readback(list(range(1, 10)), sha),
            'nine pages, digest over the eight listed': survey_readback(list(range(1, 10)), sha,
                                                                         digest_pages=list(range(1, 9))),
            'no pages': survey_readback([], sha),
            'count above the listed pairs': survey_readback([5], sha, count=2),
            'page 0 listed': survey_readback([0, 5], sha),
            'unsorted pages': survey_readback([9, 5], sha),
            'duplicate pages': survey_readback([5, 5], sha),
            'page past the end': survey_readback([64], sha, phys=[RR0 + 64]),
            'physical page outside the recovery rootfs': survey_readback([5], sha, phys=[1104 * 64 + 5]),
            'physical page in another page slot': survey_readback([5], sha, phys=[RR0 + 6]),
            'physical page inside the reported bad block': survey_readback([5], sha, bads=(1168,)),
            'writer did not finish': survey_readback([5], sha, done=0),
            'wrong magic': survey_readback([5], sha, magic=0xEEEEEEEE),
            'top-level result differs from the gate': survey_readback([5], sha, gate=0xDEAD0008),
            'another refusal': survey_readback([5], sha, result=0xDEAD000B),
            'erase started': survey_readback([5], sha, erase=1),
            'a GATE_ONLY readback': survey_readback([5], sha, variant=3),
            'a schema-2 run': survey_readback([5], sha, schema=2),
            'another image': survey_readback([5], hashlib.sha256(b'other').hexdigest()),
            'another main kernel': survey_readback([5], sha, kernel=b'X' * 4096),
            'another recovery length': survey_readback([5], sha, rr_len=RR_LEN - 4096),
            'a short readback': survey_readback([5], sha)[:1000],
        }
        for label, raw in cases.items():
            with self.subTest(label):
                pages, why = self.offer(raw)
                self.assertIsNone(pages)
                self.assertTrue(why)
        # the reference: missing, or not FiiO's bytes
        raw = survey_readback([5], sha)
        self.assertIsNone(basegate.survey_offer(raw, 'sim', sha, None)[0])
        bad_ref = self.dir / 'bad.squashfs'
        bad_ref.write_bytes(REF[:-1] + b'\x00')
        self.assertIsNone(self.offer(raw, ref=bad_ref)[0])

    def test_masked_digest_binds_the_verified_reference(self):
        self.assertEqual(basegate.masked_recovery_digest('sim', self.ref, [5, 7]),
                         hashlib.sha256(zeroed(REF, [5, 7])).hexdigest())
        short = self.dir / 'short'
        short.write_bytes(REF[:-PAGE])
        for pages in ([0], [5, 5], [7, 5], [64], list(range(1, 10))):
            with self.subTest(pages=pages), self.assertRaises(ValueError):
                basegate.masked_recovery_digest('sim', self.ref, pages)
        with self.assertRaises(ValueError):
            basegate.masked_recovery_digest('sim', short, [5])

    def test_schema2_plan_layout(self):
        plan = basegate.build_plan('sim', self.image, excluded=[5, 9], recovery_rootfs_path=self.ref)
        plain = basegate.build_plan('sim', self.image)
        w, p = struct.unpack('<68I', plan), struct.unpack('<68I', plain)
        self.assertEqual((w[1], w[3]), (2, 1))
        self.assertEqual(list(w[52:60]), [5, 9] + [0xFFFFFFFF] * 6)
        self.assertEqual(b''.join(struct.pack('>I', x) for x in w[27:35]).hex(),
                         hashlib.sha256(zeroed(REF, [5, 9])).hexdigest())
        same = [i for i in range(60) if i not in (1, 3) and not 27 <= i < 35 and not 52 <= i < 60]
        self.assertEqual([w[i] for i in same], [p[i] for i in same])
        self.assertEqual(struct.unpack('>8I', hashlib.sha256(plan[:240]).digest()), w[60:68])
        with self.assertRaises(ValueError):
            basegate.build_plan('sim', self.image, excluded=[5])        # no reference: never a schema-2 plan


    def test_more_than_eight_bad_blocks_keep_the_possible_checks(self):
        """With 9 bad blocks only 8 positions are reported; the mapping must still fit them and the total."""
        sha, nine = self.image_sha, tuple(range(1168, 1177))
        self.assertEqual(self.offer(survey_readback([5], sha, phys=[1177 * 64 + 5], bads=nine)), ([5], None))
        cases = {'a page inside an explicitly reported bad block': survey_readback([5], sha, phys=[1170 * 64 + 5],
                                                                                  bads=nine),
                 'one unreported bad block cannot place page 5 at block 1200': survey_readback(
                     [5], sha, phys=[1200 * 64 + 5], bads=nine)}
        many = bytearray(survey_readback([5], sha, phys=[1177 * 64 + 5], bads=nine))
        struct.pack_into('<I', many, 160 * 4, 200)                       # 200 bad blocks: no room for the rootfs
        cases['more bad blocks than the rootfs leaves room for'] = bytes(many)
        for label, raw in cases.items():
            with self.subTest(label):
                self.assertIsNone(self.offer(raw)[0])
        # a 150-block recovery rootfs with 60 bad blocks (8 reported): the page placement is consistent, but 140 good
        # blocks cannot hold it - refused by the fit check itself
        long_len = 150 * 64 * PAGE
        with mock.patch.dict(basegate.CATALOGUE, {'sim': dict(SIM, recovery_rootfs=(long_len, SIM['recovery_rootfs'][1]))}):
            raw = bytearray(survey_readback([5], sha, phys=[1176 * 64 + 5], bads=tuple(range(1168, 1176)),
                                            rr_len=long_len))
            struct.pack_into('<I', raw, 160 * 4, 60)
            self.assertEqual(self.offer(bytes(raw)), (None, 'the recovery rootfs does not fit its reported good blocks'))

    def test_no_stock_update_advice_after_unreadable_recovery_pages(self):
        """A base mismatch reported with unreadable recovery pages (or in a confirmed run) never tells the
        user to install FiiO's full update."""
        other = bytearray(REF); other[20 * PAGE] ^= 1
        raw = survey_readback([5], self.image_sha, ref=bytes(other), result=0xDEAD0008)
        v = basegate.read_verdict(raw)
        plain = basegate.read_verdict(survey_readback([], self.image_sha, ref=bytes(other), result=0xDEAD0008))
        self.assertIn('Install FiiO', basegate.refusal_message(plain, 'sim'))   # control: today's advice stays
        for label, msg in (('survey reported', basegate.refusal_message(v, 'sim')),
                           ('confirmed run', basegate.refusal_message(plain, 'sim', confirmed=[5]))):
            with self.subTest(label):
                self.assertNotIn('Install FiiO', msg)
                self.assertIn('damaged recovery', msg)
                self.assertIn('get help', msg)


class FlasherLogs(Workdir):
    """0xDEAD0013 -> E320/F212, the log lines, last-gate.bin kept on every host, both attempt logs kept, and every
    0xDEAD000B names its page and partition."""

    def run_flash(self, raw, host='linux', exclusion=None, append_log=False, log=None):
        class Child:
            def wait(self, timeout):
                return 1

        def start(cmd, **kwargs):
            Path(cmd[-1]).write_bytes(raw)
            return Child()
        log = log or self.dir / 'last-flash.log'
        rep = mock.Mock()
        plans = []

        def plan(*a, **k):
            plans.append((a, k))
            return b'plan'
        patches = [mock.patch.object(flasher, 'preflight'),
                   mock.patch.object(flasher, '_writer_descriptor', return_value=(768, basegate.WRITER_SCHEMAS)),
                   mock.patch.object(flasher, '_start_child', side_effect=start),
                   mock.patch.object(flasher, '_kill_child'),
                   mock.patch.object(bundle, 'native', return_value='unused'),
                   mock.patch.object(bundle, 'native_env', return_value={}),
                   mock.patch.object(flasher.basegate, 'build_plan', side_effect=plan),
                   mock.patch.object(flasher, '_sleep_inhibited'),
                   mock.patch.object(flasher.platform_probe, 'host', return_value=(host, 'x86_64'))]
        with contextlib.ExitStack() as es:
            for p in patches:
                es.enter_context(p)
            try:
                out = flasher.flash(str(self.image), 'sim', log_path=str(log), rep=rep, exclusion=exclusion,
                                    append_log=append_log)
            except flasher.FlashError as e:
                out = e
        logged = [c.args[0] for c in rep.log.call_args_list]
        return out, logged, plans, log

    def run_flash_kw(self, raw, host, exclusion, capture):
        """Run the flasher, recording the keyword arguments _start_child gets (target_ver, exclusion)."""
        class Child:
            def wait(self, timeout):
                return 1

        def start(cmd, **kwargs):
            capture.append({k: v for k, v in kwargs.items() if k in ('target_ver', 'exclusion')})
            Path(cmd[-1]).write_bytes(raw)
            return Child()
        with mock.patch.object(flasher, '_start_child', side_effect=start), \
                mock.patch.object(flasher.basegate, 'build_plan', return_value=b'plan'), \
                mock.patch.object(flasher, 'preflight'), \
                mock.patch.object(flasher, '_writer_descriptor', return_value=(768, basegate.WRITER_SCHEMAS)), \
                mock.patch.object(flasher, '_kill_child'), \
                mock.patch.object(bundle, 'native', return_value='unused'), \
                mock.patch.object(bundle, 'native_env', return_value={}), \
                mock.patch.object(flasher, '_sleep_inhibited'), \
                mock.patch.object(flasher.platform_probe, 'host', return_value=(host, 'x86_64')):
            try:
                out = flasher.flash(str(self.image), 'sim', log_path=str(self.dir / 'k.log'), rep=mock.Mock(),
                                    exclusion=exclusion)
            except flasher.FlashError as e:
                out = e
        return out

    def test_survey_refusal_is_e320_f212_with_its_lines_and_kept_readback(self):
        raw = survey_readback([5], self.image_sha)
        for host in ('linux', 'macos', 'windows'):
            with self.subTest(host=host):
                kept = self.dir / 'last-gate.bin'
                if kept.exists():
                    kept.unlink()
                out, logged, plans, log = self.run_flash(raw, host=host)
                self.assertIsInstance(out, flasher.BaseRefused)
                self.assertEqual((out.code, out.verdict['result'], out.raw), ('E320', 0xDEAD0013, raw))
                self.assertEqual(DEVICE_RESULT_CODES[0xDEAD0013][0], 'F212')
                gate = ('base gate: 0xDEAD0013 (the recovery system has unreadable pages); main kernel V9.99 ok; '
                        'recovery kernel V9.99 ok; recovery rootfs length ok; Disc base seen: unknown')
                survey = ('recovery rootfs unreadable: 1 page(s): logical 5 (offset 0x2800), physical %d; '
                          'pages recovered on re-read: 0' % (RR0 + 5))
                self.assertIn(gate, logged)
                self.assertIn(survey, logged)
                text = log.read_text()
                self.assertIn(gate, text)
                self.assertIn(survey, text)
                self.assertEqual(kept.read_bytes(), raw)

    def test_every_unreadable_page_refusal_names_page_and_partition(self):
        for page, where in ((16 * 64 + 3, 'main kernel, block 16 page 3'),
                            (1104 * 64 + 3, 'recovery kernel, block 1104 page 3'), (RR0, 'recovery rootfs, block 1168 page 0')):
            with self.subTest(where=where):
                raw = bytearray(survey_readback([], self.image_sha, result=0xDEAD000B))
                struct.pack_into('<I', raw, 162 * 4, page)
                out, logged, plans, log = self.run_flash(bytes(raw))
                self.assertIsInstance(out, flasher.BaseRefused)
                self.assertIn('unreadable page: physical page %d (%s)' % (page, where), logged)
                self.assertIn('(page %d)' % page, out.message)
                self.assertIn('do not use tools that skip this check', out.message)

    def test_second_attempt_appends_and_builds_the_confirmed_plan(self):
        log = self.dir / 'last-flash.log'
        log.write_text('ATTEMPT 1\n')
        raw = survey_readback([5], self.image_sha)
        exclusion = {'pages': [5], 'recovery_rootfs': str(self.ref), 'image_sha256': self.image_sha}
        out, logged, plans, _ = self.run_flash(raw, exclusion=exclusion, append_log=True, log=log)
        self.assertTrue(log.read_text().startswith('ATTEMPT 1\n'))
        self.assertEqual(plans[0][1], {'excluded': [5], 'recovery_rootfs_path': str(self.ref),
                                       'expected_image_sha256': self.image_sha})
        self.assertIn('changed since you confirmed', out.message)
        log.write_text('ATTEMPT 1\n')
        out, logged, plans, _ = self.run_flash(raw, log=log)
        self.assertFalse(log.read_text().startswith('ATTEMPT 1'))     # a first attempt starts a fresh log
        self.assertEqual(plans[0][1], {})
        all_read = survey_readback([], self.image_sha)
        out, _, _, _ = self.run_flash(all_read, exclusion=exclusion, append_log=True, log=log)
        self.assertIn('could be read this time', out.message)


    def test_a_replaced_image_never_reaches_the_second_plan(self):
        """The image is replaced after the service's check (here: during preflight); the schema-2 plan is
        built only for the confirmed digest, so nothing starts."""
        exclusion = {'pages': [5], 'recovery_rootfs': str(self.ref), 'image_sha256': self.image_sha}
        started = []
        with mock.patch.object(flasher, 'preflight', side_effect=lambda *a, **k: self.image.write_bytes(
                b'hsqs' + b'y' * 4092)), \
                mock.patch.object(flasher, '_writer_descriptor', return_value=(768, basegate.WRITER_SCHEMAS)), \
                mock.patch.object(flasher, '_start_child', side_effect=lambda *a, **k: started.append(1)), \
                mock.patch.object(bundle, 'native', return_value='unused'), \
                mock.patch.object(flasher.platform_probe, 'host', return_value=('linux', 'x86_64')):
            with self.assertRaises(flasher.FlashError) as cm:
                flasher.flash(str(self.image), 'sim', log_path=str(self.dir / 'l.log'), rep=mock.Mock(),
                              exclusion=exclusion, append_log=True)
        self.assertEqual(started, [])
        self.assertTrue(cm.exception.pre_launch)
        self.assertIn('the image changed after the first run', str(cm.exception))
        self.assertEqual(basegate.build_plan('sim', self.image, excluded=[5], recovery_rootfs_path=self.ref)[:4],
                         struct.pack('<I', basegate.BLOB_MAGIC))      # control: without the digest it would build

    def test_a_refused_second_plan_leaves_no_flash_workspace(self):
        """The image-mismatch exit (and a malformed exclusion) happen before any flash workspace exists."""
        made = []
        real = flasher.tempfile.mkdtemp

        def track(*a, **k):
            made.append(real(*a, **k))
            return made[-1]
        good = {'pages': [5], 'recovery_rootfs': str(self.ref), 'image_sha256': self.image_sha}
        cases = {'image replaced during preflight': (good, True),
                 'null page list': (dict(good, pages=None), False),
                 'null image digest': (dict(good, image_sha256=None), False)}
        for label, (exclusion, replace) in cases.items():
            with self.subTest(label):
                made.clear()
                self.image.write_bytes(b'hsqs' + bytes(4092))
                pre = (lambda *a, **k: self.image.write_bytes(b'hsqs' + b'y' * 4092)) if replace else None
                with mock.patch.object(flasher, 'preflight', side_effect=pre), \
                        mock.patch.object(flasher.tempfile, 'mkdtemp', side_effect=track), \
                        mock.patch.object(flasher, '_writer_descriptor', return_value=(768, basegate.WRITER_SCHEMAS)), \
                        mock.patch.object(flasher, '_start_child') as start, \
                        mock.patch.object(bundle, 'native', return_value='unused'), \
                        mock.patch.object(flasher.platform_probe, 'host', return_value=('linux', 'x86_64')):
                    with self.assertRaises(flasher.FlashError) as cm:
                        flasher.flash(str(self.image), 'sim', log_path=str(self.dir / 'l.log'), rep=mock.Mock(),
                                      exclusion=exclusion, append_log=True)
                start.assert_not_called()
                self.assertTrue(cm.exception.pre_launch)
                self.assertEqual([d for d in made if os.path.exists(d)], [])

    def test_a_failed_workspace_setup_removes_the_workspace(self):
        """The plan is valid, but writing poison.bin, plan.bin or opening the flash log fails after the
        workspace exists: E304 pre-launch, the child never starts, the workspace is removed (also on Windows)."""
        made = []
        real_mkdtemp, real_open = flasher.tempfile.mkdtemp, open

        def track(*a, **k):
            made.append(real_mkdtemp(*a, **k))
            return made[-1]
        log = self.dir / 'flash.log'
        for host in ('linux', 'windows'):
            for name in ('poison.bin', 'plan.bin', 'flash.log'):
                with self.subTest(host=host, failing=name):
                    made.clear()

                    def failing_open(path, *a, name=name, **k):
                        if os.path.basename(str(path)) == name:
                            raise OSError(28, 'No space left on device')
                        return real_open(path, *a, **k)
                    with mock.patch.object(flasher, 'preflight'), \
                            mock.patch.object(flasher, 'open', create=True, side_effect=failing_open), \
                            mock.patch.object(flasher.tempfile, 'mkdtemp', side_effect=track), \
                            mock.patch.object(flasher, '_writer_descriptor', return_value=(768, basegate.WRITER_SCHEMAS)), \
                            mock.patch.object(flasher, '_start_child') as start, \
                            mock.patch.object(bundle, 'native', return_value='unused'), \
                            mock.patch.object(flasher.basegate, 'build_plan', return_value=b'plan'), \
                            mock.patch.object(flasher.platform_probe, 'host', return_value=(host, 'x86_64')):
                        with self.assertRaises(flasher.FlashError) as cm:
                            flasher.flash(str(self.image), 'sim', log_path=str(log), rep=mock.Mock())
                    start.assert_not_called()
                    self.assertTrue(cm.exception.pre_launch)
                    self.assertEqual(len(made), 1)
                    self.assertFalse(os.path.exists(made[0]))

    def test_the_windows_child_gets_the_authorized_exclusion(self):
        """On Windows the flasher hands the child exactly the exclusion it built the plan from."""
        exclusion = {'pages': [5], 'recovery_rootfs': str(self.ref), 'image_sha256': self.image_sha}
        for host, excl, want in (('windows', exclusion, {'target_ver': 'sim', 'exclusion': exclusion}),
                                 ('windows', None, {'target_ver': 'sim'}), ('linux', exclusion, {})):
            with self.subTest(host=host, confirmed=excl is not None):
                seen = []
                self.run_flash_kw(survey_readback([5], self.image_sha), host=host, exclusion=excl, capture=seen)
                self.assertEqual(seen, [want])

    def test_an_unfinished_run_never_carries_settlement_evidence(self):
        """The same gate word 1; without DONE the error carries no verdict (only observed_verdict); with
        DONE and 0xDEAD0003 it does."""
        unfinished = survey_readback([5], self.image_sha, result=0xDEAD0003, gate=1, erase=1, done=0)
        finished = survey_readback([5], self.image_sha, result=0xDEAD0003, gate=1, erase=1)
        out, _, _, _ = self.run_flash(unfinished)
        self.assertEqual(out.code, 'E310')
        self.assertIsNone(getattr(out, 'verdict', None))
        self.assertEqual(out.observed_verdict['result'], 1)
        out, _, _, _ = self.run_flash(finished)
        self.assertEqual((out.code, out.verdict['result']), ('E310', 1))

    def test_a_gate_pass_then_write_failure_logs_the_actual_exclusions(self):
        """A confirmed gate pass followed by a write failure still logs the pages actually excluded."""
        exclusion = {'pages': [5], 'recovery_rootfs': str(self.ref), 'image_sha256': self.image_sha}
        log = self.dir / 'last-flash.log'
        failed = survey_readback([5], self.image_sha, result=0xDEAD0003, gate=1, erase=1, schema=2)
        out, logged, _, _ = self.run_flash(failed, exclusion=exclusion, append_log=True, log=log)
        self.assertEqual(out.code, 'E310')
        line = 'base gate: base verified (V9.99) with 1 recovery page(s) excluded, as confirmed: [5]'
        self.assertIn(line, logged)
        self.assertIn(line, log.read_text())
        out, logged, _, _ = self.run_flash(survey_readback([5], self.image_sha, result=0xDEAD0003, gate=1, erase=1,
                                                           schema=2, done=0), exclusion=exclusion, log=log)
        self.assertFalse(any('base verified' in l for l in logged))      # an unfinished readback is no evidence


class ServiceFlow(Workdir):
    """The service flow. Real service.py + state.py; the image build and the flasher mocked at their boundary."""

    def setUp(self):
        super().setUp()
        self.home = self.dir / 'home'
        self.env = mock.patch.dict(os.environ, {'DISKOS_INSTALLER_HOME': str(self.home)})
        self.env.start()
        self.rep = mock.Mock()

    def tearDown(self):
        self.env.stop()
        super().tearDown()

    def confirm(self, answers=None, capable=True, on_reconnect=None):
        asked = []

        def confirm(summary):
            asked.append(summary)
            if summary.get('action') == service.RECOVERY_RECONNECT_ACTION and on_reconnect:
                on_reconnect()
            return (answers or {}).get(summary.get('action'), True)
        if capable:
            confirm.recovery_pages = True
        return confirm, asked

    def fake_extract_ref(self, zip_path, mver, out):
        Path(out).write_bytes(REF)
        return out

    def install(self, flashes, confirm, firmware='fw.zip', ref_effect=None):
        """flashes: one callable per expected flash call -> its result (or raise). Returns (result, calls)."""
        calls = []

        def flash(image, mver, log_path=None, rep=None, exclusion=None, append_log=False):
            calls.append({'image': image, 'mver': mver, 'exclusion': exclusion, 'append_log': append_log,
                          'pending': [g for g in state._gen_names() if g != state.current_generation()],
                          'image_sha': hashlib.sha256(Path(image).read_bytes()).hexdigest()})
            if len(calls) > len(flashes):
                raise AssertionError('unexpected flash call %d' % len(calls))
            return flashes[len(calls) - 1](image)

        def build(stock_sq, ui_bin, variant, out_bin, work, rep=None, **kw):
            Path(out_bin).write_bytes(b'hsqs' + bytes(4092))

        def extract_stock(fw, out, work, rep=None):
            Path(out).write_bytes(b'hsqs' + bytes(100))
        ui_bin = self.dir / 'mq_ui'
        ui_bin.write_bytes(b'\x7fELF')
        patches = [mock.patch.object(service, 'require_firmware_dependencies'),
                   mock.patch.object(imagebuild, 'extract_stock_rootfs', side_effect=extract_stock),
                   mock.patch.object(imagebuild, 'validate_stock_rootfs', return_value='sim'),
                   mock.patch.object(imagebuild, 'require_installable'),
                   mock.patch.object(imagebuild, 'resolve_ota_config', return_value=None),
                   mock.patch.object(imagebuild, 'describe_ota', return_value='off'),
                   mock.patch.object(imagebuild, 'build_image', side_effect=build),
                   mock.patch.object(imagebuild, 'extract_recovery_rootfs',
                                     side_effect=ref_effect or self.fake_extract_ref),
                   mock.patch.object(service, '_padded_stock', side_effect=lambda p: p),
                   mock.patch.object(flasher, 'preflight'),
                   mock.patch.object(flasher, 'flash', side_effect=flash)]
        params = {'firmware': firmware, 'stock': None if firmware else str(self.dir / 'stock.squashfs'),
                  'ui_binary': str(ui_bin), 'variant': 'public'}
        if not firmware:
            (self.dir / 'stock.squashfs').write_bytes(b'hsqs' + bytes(100))
        with contextlib.ExitStack() as es:
            for p in patches:
                es.enter_context(p)
            try:
                out = service.do_install(params, self.rep, confirm)
            except BaseException as e:
                out = e
        return out, calls

    def survey_refusal(self, pages=(5,), **kw):
        def f(image):
            raw = survey_readback(list(pages), hashlib.sha256(Path(image).read_bytes()).hexdigest(), **kw)
            v = basegate.read_verdict(raw)
            raise flasher.BaseRefused(basegate.refusal_message(v, 'sim'), v, raw=raw)
        return f

    @staticmethod
    def passed(pages=(5,)):
        def f(image):
            return {'result': 0x600DF10C, 'gate': {'result': 1, 'survey': {
                'count': len(pages), 'recovered': 0, 'pages': [(p, RR0 + p) for p in pages]}}}
        return f

    def logs(self):
        return [c.args[0] for c in self.rep.log.call_args_list]

    def check_startup_note(self, result, mode, expected, exit_code):
        from diskos_installer import __main__ as cli

        note = ("If the Disc starts in the FiiO interface, a saved Default UI = Stock may be the reason. "
                "Hold Volume Up while powering on, then set Settings > Device > Startup > Default UI to diskOS.")
        failed = isinstance(result, Exception)
        with self.subTest(frontend='service'):
            self.assertEqual(None if failed else result.get('startup_note'), note if expected else None)

        app = mock.MagicMock()
        app.mode.get.return_value = mode
        app.flashing = True
        if failed:
            gui.App._fail(app, str(result))
        else:
            gui.App._finish(app, result)
        with self.subTest(frontend='GUI'):
            app._present.assert_called_once()
            self.assertEqual(app._present.call_args.args[0], 'err' if failed else 'ok')
            self.assertEqual(str(app._present.call_args).count(note), int(expected))

        command, flow = ('install', 'do_install') if mode == 'install' else ('restore-stock', 'do_restore')
        output = io.StringIO()
        with mock.patch.object(cli, '_Lock'), mock.patch.object(flasher, 'flash_eligible', return_value=True), \
                mock.patch.object(service, flow, return_value=result, side_effect=result if failed else None), \
                contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
            code = cli.main([command, '--firmware', 'fw.zip', '--yes'])
        with self.subTest(frontend='CLI'):
            self.assertEqual(code, exit_code)
            self.assertEqual(output.getvalue().count(note), int(expected))

    def test_startup_note_on_install_and_repair_success(self):
        for installed in (False, True):
            with self.subTest(reinstall=installed):
                state.save({'installed': installed})
                confirm, _ = self.confirm()
                out, _ = self.install([self.passed(pages=())], confirm)
                self.assertTrue(out['ok'])
                self.check_startup_note(out, 'install', expected=True, exit_code=0)

    def test_startup_note_absent_on_install_failure_and_stock_restore(self):
        confirm, _ = self.confirm()
        failure = flasher.FlashError('verification failed', code='E310')
        out, _ = self.install([mock.Mock(side_effect=failure)], confirm)
        self.assertIs(out, failure)
        self.check_startup_note(out, 'install', expected=False, exit_code=1)

        out, _ = self.restore([self.passed(pages=())], confirm)
        self.assertTrue(out['ok'])
        self.check_startup_note(out, 'restore', expected=False, exit_code=0)

    def test_accept_runs_the_whole_gate_again_with_exactly_the_confirmed_pages(self):
        confirm, asked = self.confirm()
        out, calls = self.install([self.survey_refusal(), self.passed()], confirm)
        self.assertEqual(out.get('ok'), True, out)
        self.assertEqual([c['exclusion'] for c in calls], [None, {'pages': [5], 'recovery_rootfs': calls[1]['exclusion']['recovery_rootfs'],
                                                                 'image_sha256': calls[0]['image_sha']}])
        self.assertEqual(Path(calls[1]['exclusion']['recovery_rootfs']).read_bytes(), REF)
        self.assertEqual((calls[0]['image'], calls[0]['image_sha']), (calls[1]['image'], calls[1]['image_sha']))
        self.assertEqual([c['append_log'] for c in calls], [False, True])
        self.assertEqual(len(calls[0]['pending']), 1)
        self.assertEqual(calls[1]['pending'], calls[0]['pending'])          # the same pending generation is held
        self.assertEqual(state.current_generation(), calls[0]['pending'][0])  # ...and committed after the pass
        actions = [s['action'] for s in asked]
        self.assertEqual(actions, ['install', service.RECOVERY_PAGES_ACTION, service.RECOVERY_RECONNECT_ACTION])
        text = asked[1]['text']
        self.assertIn('could not read recovery page 5.', text)
        self.assertIn('Continue with installing diskOS on this Disc and allow only the listed unreadable pages?', text)
        self.assertEqual(asked[2]['text'], service.RECONNECT_TEXT)
        st = state.load()
        self.assertEqual((st['recovery_pages_confirmed'], st['recovery_pages_excluded']), ([5], [5]))
        self.assertTrue(st['confirmed_at'].endswith('Z'))
        self.assertTrue(any(l.startswith('user confirmed at ') and '[5] excluded (attempt 2 follows)' in l
                            for l in self.logs()))
        self.assertIn(mock.call('Installed. Recovery page 5 is still unreadable and was left out of the check, as '
                                'you confirmed.'), self.rep.ok.call_args_list)

    def test_decline_writes_nothing_and_discards_with_the_real_reason(self):
        for action in (service.RECOVERY_PAGES_ACTION, service.RECOVERY_RECONNECT_ACTION):
            with self.subTest(action=action):
                confirm, asked = self.confirm({action: False})
                out, calls = self.install([self.survey_refusal()], confirm)
                self.assertEqual(out, {'ok': False, 'aborted': True})
                self.assertEqual(len(calls), 1)
                self.assertEqual([g for g in state._gen_names() if g != state.current_generation()], [])
                self.assertTrue(any('discarded (nothing was written: ' in l for l in self.logs()))

    def test_no_offer_when_a_condition_fails(self):
        other = bytearray(REF); other[20 * PAGE] ^= 1
        cases = {'readable mismatch': dict(ref=bytes(other)), 'nine pages': dict(pages=tuple(range(1, 10))),
                 'erase started': dict(erase=1)}
        for label, kw in cases.items():
            with self.subTest(label):
                pages = kw.pop('pages', (5,))
                confirm, asked = self.confirm()
                out, calls = self.install([self.survey_refusal(pages, **kw)], confirm)
                self.assertIsInstance(out, flasher.BaseRefused)
                self.assertEqual(out.code, 'E320')
                self.assertEqual(len(calls), 1)
                self.assertNotIn(service.RECOVERY_PAGES_ACTION, [s['action'] for s in asked])
                self.assertEqual([g for g in state._gen_names() if g != state.current_generation()], [])
        # the reference zip is not the target's, or cannot be read at all: no offer, a plain E320
        for effect in (imagebuild.BuildError('not it', code='E215'), zipfile.BadZipFile('bad CRC'), OSError('gone')):
            with self.subTest(effect=repr(effect)):
                confirm, asked = self.confirm()
                out, calls = self.install([self.survey_refusal()], confirm, ref_effect=mock.Mock(side_effect=effect))
                self.assertIsInstance(out, flasher.BaseRefused)
                self.assertEqual(out.code, 'E320')
                self.assertNotIn(service.RECOVERY_PAGES_ACTION, [s['action'] for s in asked])
                self.assertEqual([g for g in state._gen_names() if g != state.current_generation()], [])

    def test_a_standalone_rootfs_install_asks_for_the_official_zip(self):
        confirm, asked = self.confirm()
        out, calls = self.install([self.survey_refusal()], confirm, firmware=None)
        self.assertIsInstance(out, flasher.BaseRefused)
        self.assertIn('--firmware <zip>', out.message)
        self.assertNotIn(service.RECOVERY_PAGES_ACTION, [s['action'] for s in asked])

    def test_a_callback_without_recovery_consent_support_refuses(self):
        confirm, asked = self.confirm(capable=False)
        out, calls = self.install([self.survey_refusal()], confirm)
        self.assertIsInstance(out, flasher.BaseRefused)
        self.assertEqual(out.code, 'E320')
        self.assertIn('command-line installer', out.message)
        self.assertEqual(len(calls), 1)
        self.assertNotIn(service.RECOVERY_PAGES_ACTION, [s['action'] for s in asked])
        self.assertEqual([g for g in state._gen_names() if g != state.current_generation()], [])

    def test_a_changed_image_between_runs_is_refused(self):
        confirm, asked = self.confirm(on_reconnect=lambda: Path(self.last_image).write_bytes(b'hsqs' + b'x' * 4092))

        def first(image):
            self.last_image = image
            return self.survey_refusal()(image)
        out, calls = self.install([first], confirm)
        self.assertIsInstance(out, flasher.BaseRefused)
        self.assertIn('image changed', out.message)
        self.assertEqual(len(calls), 1)

    def test_second_run_changed_set_is_refused_and_discarded(self):
        confirm, _ = self.confirm()
        out, calls = self.install([self.survey_refusal(), self.survey_refusal((5, 9))], confirm)
        self.assertIsInstance(out, flasher.BaseRefused)
        self.assertEqual(len(calls), 2)                    # no third run
        self.assertEqual([g for g in state._gen_names() if g != state.current_generation()], [])

    def test_app_retry_reoffers_only_a_valid_changed_survey(self):
        confirm, asked = self.confirm()
        confirm.recheck_recovery_pages = True
        out, calls = self.install([self.survey_refusal(), self.survey_refusal((5, 9), schema=2),
                                   self.passed((5, 9))], confirm)
        self.assertTrue(out['ok'])
        self.assertEqual([c['exclusion']['pages'] for c in calls[1:]], [[5], [5, 9]])
        self.assertEqual([c['append_log'] for c in calls], [False, True, True])
        self.assertEqual([c['pending'] for c in calls], [calls[0]['pending']] * 3)
        self.assertEqual([c['image_sha'] for c in calls], [calls[0]['image_sha']] * 3)
        self.assertEqual([s['action'] for s in asked], ['install', service.RECOVERY_PAGES_ACTION,
                         service.RECOVERY_RECONNECT_ACTION, 'install', service.RECOVERY_PAGES_ACTION,
                         service.RECOVERY_RECONNECT_ACTION, 'install'])
        self.assertEqual(state.load()['recovery_pages_confirmed'], [5, 9])
        self.assertEqual(state.load()['recovery_pages_excluded'], [5, 9])

    def test_app_retry_does_not_reoffer_an_invalid_or_unchanged_survey(self):
        cases = (self.survey_refusal((5, 9)), self.survey_refusal((5,), schema=2),
                 self.survey_refusal((), schema=2), self.survey_refusal((5, 9), schema=2, erase=1),
                 self.survey_refusal((5, 9), schema=2, digest_pages=(5,)),
                 self.survey_refusal(tuple(range(1, 10)), schema=2))
        for second in cases:
            with self.subTest(second=second):
                confirm, asked = self.confirm()
                confirm.recheck_recovery_pages = True
                out, calls = self.install([self.survey_refusal(), second], confirm)
                self.assertIsInstance(out, flasher.BaseRefused)
                self.assertEqual(len(calls), 2)
                self.assertEqual(len([s for s in asked if s['action'] == service.RECOVERY_PAGES_ACTION]), 1)
                self.assertEqual(state._gen_names(), [])
                self.assertIsNone(state.load()['recovery_pages_excluded'])

    def test_second_run_interrupted_keeps_the_pending_backup(self):
        confirm, _ = self.confirm()

        def interrupt(image):
            raise KeyboardInterrupt()
        out, calls = self.install([self.survey_refusal(), interrupt], confirm)
        self.assertIsInstance(out, KeyboardInterrupt)
        self.assertEqual(len([g for g in state._gen_names() if g != state.current_generation()]), 1)
        self.assertIsNone(state.current_generation())

    def test_second_run_write_failure_after_the_gate_commits(self):
        confirm, _ = self.confirm()

        def write_failed(image):
            e = flasher.FlashError('write failed', code='E310')
            e.verdict = {'result': 1}
            raise e
        out, calls = self.install([self.survey_refusal(), write_failed], confirm)
        self.assertIsInstance(out, flasher.FlashError)
        self.assertEqual(state.current_generation(), calls[1]['pending'][0])

    def test_other_refusals_discard_with_their_own_reason(self):
        confirm, _ = self.confirm()

        def refused(image):
            raw = survey_readback([], hashlib.sha256(Path(image).read_bytes()).hexdigest(), result=0xDEAD000B)
            raise flasher.BaseRefused('x', basegate.read_verdict(raw), raw=raw)
        out, calls = self.install([refused], confirm)
        self.assertIsInstance(out, flasher.BaseRefused)
        self.assertTrue(any('discarded (nothing was written: a base partition has an unreadable page' in l
                            for l in self.logs()))

    def flasher_error(self, raw):
        """Run the REAL flasher result path on `raw` and return the FlashError it raises."""
        holder = FlasherLogs('test_second_attempt_appends_and_builds_the_confirmed_plan')
        holder.dir, holder.image, holder.ref = self.dir, self.image, self.ref
        out, _, _, _ = holder.run_flash(raw)
        self.assertIsInstance(out, flasher.FlashError)
        return out

    def test_an_unfinished_second_run_keeps_the_new_backup_uncommitted(self):
        """Gate word 1 without DONE keeps the pending generation uncommitted; with DONE and 0xDEAD0003 the
        pending generation is committed."""
        for done, committed in ((0, False), (0x55555555, True)):
            with self.subTest(done=done):
                err = self.flasher_error(survey_readback([5], self.image_sha, result=0xDEAD0003, gate=1, erase=1,
                                                         done=done))
                confirm, _ = self.confirm()

                def second(image, err=err):
                    raise err
                before = set(state._gen_names())
                out, calls = self.install([self.survey_refusal(), second], confirm)
                self.assertIs(out, err)
                (pending,) = set(calls[1]['pending']) - before
                self.assertEqual(state.current_generation() == pending, committed)
                if not committed:
                    self.assertIn(pending, state._gen_names())

    def test_every_pre_write_failure_settles_the_backup(self):
        """The image unreadable at either hash, or no build directory for the reference: nothing more
        runs and the pending generation is discarded with the real reason."""
        def gone():
            os.remove(self.last_image)
        cases = {'image gone before the second run': dict(on_reconnect=gone, why='could not reread the image'),
                 'no build directory': dict(build_dir=OSError('no space'), why='no verified reference recovery rootfs')}
        for label, case in cases.items():
            with self.subTest(label):
                confirm, asked = self.confirm(on_reconnect=case.get('on_reconnect'))

                with contextlib.ExitStack() as es:
                    def first(image):
                        self.last_image = image
                        if 'build_dir' in case:                          # from the first refusal on
                            es.enter_context(mock.patch.object(state, 'build_dir', side_effect=case['build_dir']))
                        return self.survey_refusal()(image)
                    out, calls = self.install([first], confirm)
                self.assertIsInstance(out, flasher.BaseRefused)
                self.assertEqual(len(calls), 1)
                self.assertEqual([g for g in state._gen_names() if g != state.current_generation()], [])
                self.assertTrue(any('discarded' in l and case['why'] in l for l in self.logs()), self.logs())
        # the image unreadable at the FIRST hash (right after the first refusal)
        confirm, _ = self.confirm()

        def first_then_gone(image):
            try:
                self.survey_refusal()(image)
            finally:
                os.remove(image)
        out, calls = self.install([first_then_gone], confirm)
        self.assertIsInstance(out, flasher.BaseRefused)
        self.assertEqual([g for g in state._gen_names() if g != state.current_generation()], [])
        self.assertTrue(any('discarded' in l and 'could not reread the image' in l for l in self.logs()))

    def test_second_run_all_recovered_is_discarded_with_its_own_reason(self):
        """A second-run 0xDEAD0013 with every page readable says so in the discard reason."""
        confirm, _ = self.confirm()
        out, calls = self.install([self.survey_refusal(), self.survey_refusal(pages=(), schema=2)], confirm)
        self.assertIsInstance(out, flasher.BaseRefused)
        self.assertTrue(any('discarded (' in l and 'could be read this time' in l for l in self.logs()), self.logs())

    def test_a_write_failure_after_the_gate_records_the_actual_exclusions(self):
        """State.json keeps the pages the passing gate excluded even when the write then failed."""
        err = self.flasher_error(survey_readback([5], self.image_sha, result=0xDEAD0003, gate=1, erase=1, schema=2))
        confirm, _ = self.confirm()

        def second(image):
            raise err
        out, calls = self.install([self.survey_refusal(), second], confirm)
        self.assertIs(out, err)
        self.assertEqual(state.load()['recovery_pages_excluded'], [5])

    def test_a_failed_history_save_does_not_claim_a_flash_succeeded(self):
        """The consent's state save runs before the second flash; its warning is neutral."""
        confirm, _ = self.confirm({service.RECOVERY_RECONNECT_ACTION: False})
        with contextlib.ExitStack() as es:
            def first(image):                                    # the state file becomes unwritable after run 1
                es.enter_context(mock.patch.object(state, 'save', side_effect=OSError('read-only')))
                return self.survey_refusal()(image)
            out, calls = self.install([first], confirm)
        warned = [c.args[0] for c in self.rep.warning.call_args_list]
        self.assertTrue(any('could not save local installer history' in w for w in warned), warned)
        self.assertFalse(any('flash succeeded' in w for w in warned))

    def test_an_interruption_before_the_second_flash_discards_the_backup(self):
        """Ctrl-C (or any exception) at either question or either image hash: the second flash never
        starts and the pending generation is discarded with that reason; an interruption DURING the second flash
        still keeps it (test_second_run_interrupted_keeps_the_pending_backup)."""
        def raising_confirm(action):
            confirm, _ = self.confirm()

            def c(summary):
                if summary.get('action') == action:
                    raise KeyboardInterrupt()
                return confirm(summary)
            c.recovery_pages = True
            return c
        cases = {'at the question': (raising_confirm(service.RECOVERY_PAGES_ACTION), None),
                 'at the reconnect question': (raising_confirm(service.RECOVERY_RECONNECT_ACTION), None),
                 'during the first image hash': (self.confirm()[0], 1),
                 'during the second image hash': (self.confirm()[0], 2)}
        real = service._sha256_file
        for label, (confirm, nth) in cases.items():
            with self.subTest(label):
                seen = []

                def sha(path, nth=nth):
                    seen.append(path)
                    if len(seen) == nth:
                        raise KeyboardInterrupt()
                    return real(path)
                with mock.patch.object(service, '_sha256_file', side_effect=sha):
                    out, calls = self.install([self.survey_refusal()], confirm)
                self.assertIsInstance(out, KeyboardInterrupt)
                self.assertEqual(len(calls), 1)
                self.assertEqual([g for g in state._gen_names() if g != state.current_generation()], [])
                self.assertTrue(any('discarded (second flash did not start: KeyboardInterrupt)' in l
                                    for l in self.logs()), self.logs())

    def test_the_backup_is_settled_once_and_never_skipped(self):
        """(a) Ctrl-C while the decline's discard is being logged: exactly one discard attempt, with
        the decline reason; (b) the state directory lookup failing after both answers: the second flash still runs
        (the log path was resolved once, before the questions)."""
        real_settle = service._settle
        settles = []

        def interrupted_settle(action, pending, rep, note):
            settles.append((action, note))
            real_settle(action, pending, rep, note)
            raise KeyboardInterrupt()
        confirm, _ = self.confirm({service.RECOVERY_PAGES_ACTION: False})
        with mock.patch.object(service, '_settle', side_effect=interrupted_settle):
            out, calls = self.install([self.survey_refusal()], confirm)
        self.assertIsInstance(out, KeyboardInterrupt)
        self.assertEqual(len(calls), 1)
        self.assertEqual(settles, [('discard', 'discarded (nothing was written: you declined to continue with '
                                               'unreadable recovery pages)')])
        # (b)
        real_dir = state.state_dir
        broken = []

        def state_dir():
            if broken:
                broken.pop()
                raise OSError('state directory gone')
            return real_dir()
        confirm, _ = self.confirm(on_reconnect=lambda: broken.append(1))
        with mock.patch.object(state, 'state_dir', side_effect=state_dir):
            out, calls = self.install([self.survey_refusal(), self.passed()], confirm)
        self.assertEqual(len(calls), 2, out)
        self.assertEqual(out.get('ok'), True, out)

    # ---- restore-stock ----
    def restore(self, flashes, confirm, firmware='fw.zip', saved=False, mver='sim'):
        calls = []

        def flash(image, mver, log_path=None, rep=None, exclusion=None, append_log=False):
            calls.append({'exclusion': exclusion, 'image': image,
                          'pending': [g for g in state._gen_names() if g != state.current_generation()],
                          'current': state.current_generation()})
            return flashes[len(calls) - 1](image)

        def extract_stock(fw, out, work, rep=None):
            Path(out).write_bytes(b'hsqs' + bytes(100))
        if saved:
            src = self.dir / 'saved.bin'
            src.write_bytes(b'hsqs' + bytes(100))
            gen, _ = state.stage_stock_generation(str(src), {'main_os_ver': mver})
            state.promote_generation(gen)
        patches = [mock.patch.object(service, 'require_firmware_dependencies'),
                   mock.patch.object(imagebuild, 'extract_stock_rootfs', side_effect=extract_stock),
                   mock.patch.object(imagebuild, 'validate_stock_rootfs', return_value=mver),
                   mock.patch.object(imagebuild, 'extract_recovery_rootfs', side_effect=self.fake_extract_ref),
                   mock.patch.object(service, '_padded_stock', side_effect=lambda p: p),
                   mock.patch.object(service, '_ensure_full_size', side_effect=lambda p, rep: p),
                   mock.patch.object(flasher, 'preflight'),
                   mock.patch.object(flasher, 'flash', side_effect=flash)]
        with contextlib.ExitStack() as es:
            for p in patches:
                es.enter_context(p)
            try:
                out = service.do_restore({'firmware': firmware}, self.rep, confirm)
            except BaseException as e:
                out = e
        return out, calls

    def test_restore_from_zip_holds_its_pending_image_through_both_runs(self):
        confirm, asked = self.confirm()
        out, calls = self.restore([self.survey_refusal(), self.passed()], confirm)
        self.assertEqual(out.get('ok'), True, out)
        self.assertEqual(calls[0]['image'], calls[1]['image'])
        self.assertTrue(Path(calls[1]['image']).exists())
        self.assertEqual(calls[0]['pending'], calls[1]['pending'])
        self.assertIn('Continue with restoring stock firmware on this Disc', asked[1]['text'])
        self.assertIn(mock.call('Stock restored. Recovery page 5 is still unreadable and was left out of the check, '
                                'as you confirmed.'), self.rep.ok.call_args_list)

    def test_restore_of_a_saved_backup(self):
        # no zip, so no verified reference and no question; the saved backup stays current
        confirm, asked = self.confirm()
        out, calls = self.restore([self.survey_refusal()], confirm, firmware=None, saved=True)
        self.assertIsInstance(out, flasher.BaseRefused)          # no zip: no reference, no question
        self.assertIn('--firmware <zip>', out.message)
        self.assertEqual(state.current_generation(), calls[0]['current'])
        self.assertNotIn(service.RECOVERY_PAGES_ACTION, [s['action'] for s in asked])


class CommandLineAnswer(unittest.TestCase):
    """--yes never answers the recovery-pages question; it needs a y typed at a terminal."""

    def test_yes_does_not_answer_and_no_tty_refuses(self):
        from diskos_installer import __main__ as cli
        summary = {'action': service.RECOVERY_PAGES_ACTION, 'pages': [5],
                   'text': service.recovery_pages_text([5], '257', 'installing diskOS')}
        for yes in (True, False):
            confirm = cli._cli_confirm(yes)
            self.assertTrue(confirm.recovery_pages)
            with mock.patch.object(cli.sys.stdin, 'isatty', return_value=False), \
                    mock.patch.object(cli.ui, 'confirm', return_value=True) as asked, \
                    contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                self.assertFalse(confirm(summary))
                asked.assert_not_called()
            for answer in (True, False):
                with mock.patch.object(cli.sys.stdin, 'isatty', return_value=True), \
                        mock.patch.object(cli.ui, 'confirm', return_value=answer) as asked, \
                        contextlib.redirect_stdout(io.StringIO()):
                    self.assertEqual(confirm(summary), answer)
                    self.assertIn('allow only the listed unreadable pages?', asked.call_args.args[0])
                    self.assertIs(asked.call_args.kwargs.get('default'), False)

    def test_texts_are_ascii(self):
        for text in (service.recovery_pages_text([5, 9], '257', 'restoring stock firmware'), service.RECONNECT_TEXT,
                     basegate.GATE_CODES[0xDEAD0013], DEVICE_RESULT_CODES[0xDEAD0013][1]):
            text.encode('ascii')

    def test_warning_matches_the_app_copy_for_both_operations(self):
        warning = ("Avoid FiiO firmware updates on this Disc until diskOS supports repairing the recovery area. "
                   "A FiiO update rewrites the recovery area and then starts from it, so with this page it could "
                   "leave the Disc unable to start.")
        for action in ("Installing diskOS", "Restoring stock firmware"):
            operation = action[0].lower() + action[1:]
            text = service.recovery_pages_text([1234], "257", operation)
            self.assertIn(f"{action} does not touch the recovery area", text)
            self.assertIn(warning, text)

    def test_multiple_pages_use_plural_warning_in_cli_and_gui(self):
        pages = [5, 9]
        for operation in ("installing diskOS", "restoring stock firmware"):
            with self.subTest(operation=operation):
                summary, _, _ = gui.App._recovery_confirm_content({
                    "action": service.RECOVERY_PAGES_ACTION, "pages": pages,
                    "version": "V2.57", "operation": operation,
                })
                self.assertIn("with these pages", summary["warning"])
                text = service.recovery_pages_text(pages, "257", operation)
                self.assertIn(summary["warning"], text)


class WindowsChildPlan(Workdir):
    """The Windows child admits the exact schema-1 plan when the parent authorized no exclusion, and
    otherwise only the exact schema-2 plan it rebuilds itself from the authorized exclusion (pages, the verified
    reference, the image digest)."""

    def test_admission(self):
        plain = basegate.build_plan('sim', self.image)
        conf = basegate.build_plan('sim', self.image, excluded=[5, 9], recovery_rootfs_path=self.ref)
        auth = {'pages': [5, 9], 'recovery_rootfs': str(self.ref), 'image_sha256': self.image_sha}
        self.assertTrue(flash_child.plan_admitted(plain, 'sim', str(self.image)))
        self.assertFalse(flash_child.plan_admitted(conf, 'sim', str(self.image)))        # no consent: never schema 2
        self.assertTrue(flash_child.plan_admitted(conf, 'sim', str(self.image), auth))
        self.assertFalse(flash_child.plan_admitted(plain, 'sim', str(self.image), auth))  # consent binds schema 2

        def reseal(words):
            body = struct.pack('<60I', *words[:60])
            return body + struct.pack('<8I', *struct.unpack('>8I', hashlib.sha256(body).digest()))
        w = list(struct.unpack('<68I', conf))
        self.assertEqual(reseal(w), conf)
        bad = {'image digest': {36: w[36] ^ 1}, 'main kernel digest': {9: w[9] ^ 1}, 'recovery kernel': {18: w[18] ^ 1},
               'recovery length': {26: w[26] - 4096}, 'image length': {35: w[35] - 1}, 'base id': {4: w[4] ^ 1},
               'catalogue': {44: w[44] ^ 1}, 'flags 0': {3: 0}, 'schema 3': {1: 3}, 'page 0': {52: 0},
               'unsorted': {52: 9, 53: 5}, 'after padding': {55: 7}, 'empty': {52: 0xFFFFFFFF, 53: 0xFFFFFFFF},
               'past the end': {53: 64}, 'recovery digest': {27: w[27] ^ 1}, 'another list': {53: 10}}
        for label, change in bad.items():
            with self.subTest(label):
                x = list(w)
                for k, v in change.items():
                    x[k] = v
                self.assertFalse(flash_child.plan_admitted(reseal(x), 'sim', str(self.image), auth))
        broken = bytearray(conf); broken[-1] ^= 1
        self.assertFalse(flash_child.plan_admitted(bytes(broken), 'sim', str(self.image), auth))
        self.assertFalse(flash_child.plan_admitted(conf[:-4], 'sim', str(self.image), auth))
        other_ref = self.dir / 'other.squashfs'
        other_ref.write_bytes(REF[:-1] + b'\x01')
        for label, change in {'another authorized list': {'pages': [5]},
                              'another reference': {'recovery_rootfs': str(other_ref)},
                              'a missing reference': {'recovery_rootfs': str(self.dir / 'gone')},
                              'another image digest': {'image_sha256': hashlib.sha256(b'other').hexdigest()},
                              'an extra key': {'extra': 1}, 'a missing key': None, 'not a dict': 'x'}.items():
            with self.subTest(label):
                if change is None:
                    a = {k: v for k, v in auth.items() if k != 'image_sha256'}
                elif isinstance(change, dict):
                    a = dict(auth, **change)
                else:
                    a = change
                self.assertFalse(flash_child.plan_admitted(conf, 'sim', str(self.image), a))


class ExclusionShape(Workdir):
    """An exclusion with a null page list, reference or image digest (or a null exclusion) is never
    admitted and never builds a plan."""

    def test_null_fields_are_refused(self):
        conf = basegate.build_plan('sim', self.image, excluded=[5], recovery_rootfs_path=self.ref)
        plain = basegate.build_plan('sim', self.image)
        good = {'pages': [5], 'recovery_rootfs': str(self.ref), 'image_sha256': self.image_sha}
        self.assertTrue(flash_child.plan_admitted(conf, 'sim', str(self.image), good))
        for label, bad in (('null pages', dict(good, pages=None)), ('null digest', dict(good, image_sha256=None)),
                           ('null reference', dict(good, recovery_rootfs=None)), ('pages as a tuple', dict(good, pages=(5,)))):
            with self.subTest(label):
                with self.assertRaises(ValueError):
                    basegate.validate_exclusion(bad)
                self.assertFalse(flash_child.plan_admitted(conf, 'sim', str(self.image), bad))
                self.assertFalse(flash_child.plan_admitted(plain, 'sim', str(self.image), bad))


class WindowsChildAuthorizedCommand(unittest.TestCase):
    """A real schema-2 plan through authorized_command (the bundle gates mocked as in test_frozen_launch);
    changing the authorized list, the plan's digest, or dropping the consent refuses."""

    def setUp(self):
        import test_frozen_launch as fl
        self.fx = fl.BundleAuthorizationTests('test_bundle_manifest_and_dll_closure_verified_in_child')
        self.fx.setUp()
        self.addCleanup(self.fx.stack.close)
        self.fx.stack.enter_context(catalogue())
        self.ref = self.fx.work / 'recovery_rootfs.reference'
        self.ref.write_bytes(REF)
        self.sha = hashlib.sha256(self.fx.image.read_bytes()).hexdigest()
        self.fx.plan.write_bytes(basegate.build_plan('sim', str(self.fx.image), excluded=[5],
                                                     recovery_rootfs_path=str(self.ref)))

    def request(self, exclusion):
        import test_frozen_launch as fl
        req = dict(fl.capability(self.fx.cmd), target='sim')
        if exclusion is not None:
            req['exclusion'] = exclusion
        return req

    def test_schema2_plan_needs_the_authorized_exclusion(self):
        auth = {'pages': [5], 'recovery_rootfs': str(self.ref), 'image_sha256': self.sha}
        cmd, env = flash_child.authorized_command(self.request(auth))
        self.assertEqual(cmd, self.fx.cmd)
        for label, exclusion in (('no consent', None), ('another list', dict(auth, pages=[6])),
                                 ('another image digest', dict(auth, image_sha256='0' * 64))):
            with self.subTest(label), self.assertRaises(ValueError):
                flash_child.authorized_command(self.request(exclusion))
        null = self.request(auth)
        null['exclusion'] = None                                         # review F2 #1: a present-but-null field
        with self.assertRaises(ValueError):
            flash_child.authorized_command(null)
        self.fx.plan.write_bytes(basegate.build_plan('sim', str(self.fx.image)))
        with self.assertRaises(ValueError):                              # ...even with a plain schema-1 plan
            flash_child.authorized_command(null)
        self.fx.plan.write_bytes(basegate.build_plan('sim', str(self.fx.image), excluded=[5],
                                                     recovery_rootfs_path=str(self.ref)))
        w = list(struct.unpack('<68I', self.fx.plan.read_bytes()))
        w[27] ^= 1                                                       # another recovery digest, resealed
        body = struct.pack('<60I', *w[:60])
        self.fx.plan.write_bytes(body + struct.pack('<8I', *struct.unpack('>8I', hashlib.sha256(body).digest())))
        with self.assertRaises(ValueError):
            flash_child.authorized_command(self.request(auth))

    def test_the_parent_sends_the_exclusion_to_the_child(self):
        api = mock.Mock()
        api.CreateJobObjectW.return_value = 0                            # stop right after the request is built
        auth = {'pages': [5], 'recovery_rootfs': str(self.ref), 'image_sha256': self.sha}
        seen = {}
        real = flash_child.validate_command

        def spy(cmd):
            seen['cmd'] = cmd
            return real(cmd)
        with mock.patch.object(flasher, 'flash_eligible', return_value=True), \
                mock.patch.object(flash_child, 'validate_command', side_effect=spy), \
                mock.patch.object(flasher, 'dict', create=True, side_effect=lambda **k: seen.setdefault('req', dict(**k))):
            with self.assertRaises(OSError):
                flasher._WindowsChild(self.fx.cmd, target_ver='sim', api=api, exclusion=auth)
        self.assertEqual((seen['req']['target'], seen['req']['exclusion']), ('sim', auth))
        with mock.patch.object(flasher, 'flash_eligible', return_value=True), \
                mock.patch.object(flasher, 'dict', create=True, side_effect=lambda **k: seen.setdefault('plain', dict(**k))):
            with self.assertRaises(OSError):
                flasher._WindowsChild(self.fx.cmd, target_ver='sim', api=api)
        self.assertNotIn('exclusion', seen['plain'])


# ---- the reference recovery rootfs from the firmware zip ----------------------------------------------------------
def _encrypt(data, salt=b'01234567'):
    """openssl enc -aes-256-cbc -pbkdf2 -k fo123 (the OTA chunk format imagebuild decrypts)."""
    from Crypto.Cipher import AES
    keyiv = imagebuild._pbkdf2_sha256(imagebuild._OTA_KEY.encode(), salt, 10000, 48)
    pad = 16 - len(data) % 16
    return b'Salted__' + salt + AES.new(keyiv[:32], AES.MODE_CBC, keyiv[32:48]).encrypt(data + bytes([pad]) * pad)


def _crypto():
    try:
        import Crypto.Cipher.AES  # noqa: F401
        return True
    except ImportError:
        return False


@unittest.skipUnless(_crypto(), 'pycryptodome is not installed')
class RecoveryReference(Workdir):
    def make_zip(self, rootfs, decoy=None, listing=None, manifest_sha=None):
        """A package with a recovery/ota_v18 dir: the rootfs in 3 chunks chained by the sha list; optionally a decoy
        chunk set of another build under the same names and indices (as the V2.28/V2.40 packages carry)."""
        z = self.dir / 'fw.zip'
        sha = hashlib.sha256(rootfs).hexdigest()
        d = 'SNOWSKY/recovery/ota_v18/'
        n = len(rootfs) // 3
        chunks = [rootfs[:n], rootfs[n:2 * n], rootfs[2 * n:]]
        hs = [hashlib.sha256(c).hexdigest() for c in chunks]
        with zipfile.ZipFile(z, 'w') as zf:
            zf.writestr(d + 'ota_update.in.enc', _encrypt(
                ('ota_version=18\nimg_type=rootfs\nimg_name=rootfs.squashfs\nimg_size=%d\nimg_sha256=%s\n'
                 % (len(rootfs), manifest_sha or sha)).encode()))
            zf.writestr(d + 'rootfs.squashfs.0000.%s.enc' % sha, _encrypt(chunks[0]))
            for i in (1, 2):
                zf.writestr(d + 'rootfs.squashfs.%04d.%s.enc' % (i, hs[i]), _encrypt(chunks[i]))
            zf.writestr(d + 'ota_sha256_rootfs.squashfs.%s.enc' % sha,
                        _encrypt('\n'.join(listing or hs[1:]).encode()))
            if decoy is not None:
                dsha = hashlib.sha256(decoy).hexdigest()
                dch = [decoy[:n], decoy[n:2 * n], decoy[2 * n:]]
                zf.writestr(d + 'rootfs.squashfs.0000.%s.enc' % dsha, _encrypt(dch[0]))
                for i in (1, 2):
                    zf.writestr(d + 'rootfs.squashfs.%04d.%s.enc' % (i, hashlib.sha256(dch[i]).hexdigest()),
                                _encrypt(dch[i]))
        return z

    def test_the_chain_is_picked_by_the_manifest_digest(self):
        decoy = bytes(reversed(REF))
        out = self.dir / 'out'
        imagebuild.extract_recovery_rootfs(str(self.make_zip(REF, decoy=decoy)), 'sim', str(out))
        self.assertEqual(out.read_bytes(), REF)

    def test_a_wrong_chain_or_package_is_refused(self):
        decoy = bytes(reversed(REF))
        dh = [hashlib.sha256(c).hexdigest() for c in (decoy[RR_LEN // 3:2 * (RR_LEN // 3)], decoy[2 * (RR_LEN // 3):])]
        for label, kw, code in (('a listing that points into the other chunk set', dict(decoy=decoy, listing=dh), 'E216'),
                                ('a manifest for another rootfs', dict(manifest_sha='0' * 64), 'E215'),
                                ('a truncated listing', dict(listing=['f' * 64]), 'E216')):
            with self.subTest(label):
                out = self.dir / 'out'
                if out.exists():
                    out.unlink()
                with self.assertRaises(imagebuild.BuildError) as caught:
                    imagebuild.extract_recovery_rootfs(str(self.make_zip(REF, **kw)), 'sim', str(out))
                self.assertEqual(caught.exception.code, code)
                self.assertFalse(out.exists())


FIRMWARE_ZIPS = {'209': 'SNOWSKY_DISC_update_20260603_v209.zip', '228': 'SNOWSKY_DISC_update_20260724_v228.zip',
                 '240': 'SNOWSKY_DISC_update_20260820_v240.zip', '257': 'SNOWSKY_DISC_update_20260909_v257.zip'}


def _firmware_zip(name):
    """FiiO's official packages are not in this repo: DISKOS_FIRMWARE_ZIPS (folders, os.pathsep-separated) or the dev
    tree's research/."""
    dirs = os.environ.get('DISKOS_FIRMWARE_ZIPS', '').split(os.pathsep) + [
        str(ROOT.parent / 'research' / d) for d in ('firmware', 'firmware-archives')]
    for d in dirs:
        if d and os.path.isfile(os.path.join(d, name)):
            return os.path.join(d, name)
    return None


@unittest.skipUnless(_crypto(), 'pycryptodome is not installed')
class OfficialPackages(unittest.TestCase):
    """Per firmware version: the reassembled recovery rootfs equals the catalogue (V2.28 and V2.40 carry two chunk sets
    under the same names and indices). Skipped where FiiO's packages are not available."""

    def test_each_catalogue_version(self):
        for ver, name in FIRMWARE_ZIPS.items():
            with self.subTest(ver=ver):
                z = _firmware_zip(name)
                if z is None:
                    self.skipTest('firmware zip %s not available' % name)
                with tempfile.TemporaryDirectory() as tmp:
                    out = os.path.join(tmp, 'rr')
                    imagebuild.extract_recovery_rootfs(z, ver, out)
                    length, sha = basegate.CATALOGUE[ver]['recovery_rootfs']
                    data = Path(out).read_bytes()
                    self.assertEqual((len(data), hashlib.sha256(data).hexdigest()), (length, sha))
                    with self.assertRaises(imagebuild.BuildError):
                        imagebuild.extract_recovery_rootfs(z, '257' if ver != '257' else '240', out + '.x')


if __name__ == '__main__':
    unittest.main()
