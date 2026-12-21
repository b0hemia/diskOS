# SPDX-License-Identifier: GPL-3.0-or-later
"""The shared production result rule (diskos_installer/flashresult.py).

The pure rule is kept free of host, USB and subprocess imports. These tests need no
subprocess, USB, threads or host tools. tests/test_flash_result_wiring.py checks that the desktop flasher
takes every outcome from this rule.
"""
import ast
import itertools
import os
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))

from diskos_installer import basegate, flashresult  # noqa: E402
from diskos_installer.errors import DEVICE_RESULT_CODES  # noqa: E402

PKG = Path(flashresult.__file__).resolve().parent


def readback(magic=0x4006E006, done=0x55555555, result=0x600DF10C, gate=1, erase=0, nlog=768, length=1024):
    """The writer's 1 KiB debug block with the fields the result rule reads."""
    raw = bytearray(length)
    for index, value in ((0, magic), (5, 80), (6, nlog), (9, done), (16, result), (basegate.G_RESULT, gate),
                         (basegate.G_ERASING, erase), (basegate.G_VARIANT, 1)):
        if index * 4 + 4 <= length:
            struct.pack_into('<I', raw, index * 4, value)
    return bytes(raw)


def original_rule(raw, need_blocks=768):
    """The result handling of flasher.py before the extraction (installer 1.2.3, flasher.py:516-576), reduced to
    its decision: (code, completed, fcode, name). Kept verbatim in logic as the oracle for the extracted rule."""
    if len(raw) < 1024:
        return ('E302', False, None, None)
    w = struct.unpack('<256I', raw[:1024])
    d = {'magic': w[0], 'nlogblocks': w[6], 'done': w[9], 'result': w[16]}
    verdict = basegate.read_verdict(raw)
    complete = d['magic'] == 0x4006E006 and d['done'] == 0x55555555
    refusal = verdict['result'] in basegate.GATE_CODES and verdict['result'] not in (1, 0x9A7E0B5E)
    if complete and refusal and d['result'] == verdict['result']:
        if struct.unpack_from('<I', raw, basegate.G_ERASING * 4)[0] != 0:
            return ('E321', False, None, None)
        return ('E320', True, None, None)
    ok = (d['magic'] == 0x4006E006 and d['done'] == 0x55555555
          and d['result'] == 0x600DF10C and verdict['result'] == 1)
    completed = complete and verdict['result'] == 1 and (ok or 0xDEAD0001 <= d['result'] <= 0xDEAD0006)
    cap_ok = d['nlogblocks'] == need_blocks
    fcode, name = DEVICE_RESULT_CODES.get(d['result'], ('F000', 'UNKNOWN')) if complete else ('F000', 'UNKNOWN')
    if not ok and 'nothing written' in name:
        fcode, name = 'F000', 'UNKNOWN (unvalidated refusal)'
    if not ok:
        return ('E310', completed, fcode, name)
    if not cap_ok:
        return ('E311', completed, fcode, name)
    return ('OK', completed, fcode, name)


RESULTS = (0x600DF10C, 0xDEAD0001, 0xDEAD0002, 0xDEAD0003, 0xDEAD0004, 0xDEAD0005, 0xDEAD0006, 0xDEAD0007,
           0xDEAD0008, 0xDEAD0009, 0xDEAD000A, 0xDEAD000B, 0xDEAD000C, 0xDEAD000D, 0xDEAD000E, 0xDEAD000F,
           0xDEAD0010, 0xDEAD0011, 0xDEAD0012, 0xDEAD0013, 0x9A7E0B5E, 1, 0, 0x12345678, 0xEEEEEEEE)
GATES = (1, 0x9A7E0B5E, 0xDEAD0001, 0xDEAD0003, 0xDEAD0007, 0xDEAD0008, 0xDEAD0009, 0xDEAD0012, 0xDEAD0013, 0,
         0xEEEEEEEE)


class SharedResultRule(unittest.TestCase):
    def kind(self, raw, **kw):
        return flashresult.classify_readback(raw, **kw)['kind']

    def test_matches_the_original_flasher_rule_on_the_grid(self):
        count = 0
        for magic, done, result, gate, erase, nlog in itertools.product(
                (0x4006E006, 0xEEEEEEEE, 0), (0x55555555, 0, 0xEEEEEEEE), RESULTS, GATES,
                (0, 1, 2, 0xFFFFFFFF), (768, 580, 0, 769, 1024)):
            raw = readback(magic, done, result, gate, erase, nlog)
            r = flashresult.classify_readback(raw)
            want = original_rule(raw)
            got = (r['kind'], r['completed']) + ((None, None) if r['kind'] in ('E302', 'E320', 'E321')
                                                 else (r['fcode'], r['name']))
            self.assertEqual(got, want, (hex(magic), hex(done), hex(result), hex(gate), erase, nlog))
            count += 1
        self.assertEqual(count, 3 * 3 * len(RESULTS) * len(GATES) * 4 * 5)

    def test_success_needs_every_field(self):
        r = flashresult.classify_readback(readback())
        self.assertEqual((r['kind'], r['completed'], r['ok'], r['cap_ok']), ('OK', True, True, True))
        self.assertEqual((r['fcode'], r['name']), ('F001', 'SUCCESS'))
        for field, bad in (('magic', 0x4006E007), ('done', 0x55555554), ('result', 0x600DF10D), ('gate', 0)):
            with self.subTest(field=field):
                self.assertEqual(self.kind(readback(**{field: bad})), 'E310')

    def test_capacity_mismatch_is_e311(self):
        for nlog in (580, 767, 769, 1024, 0):
            with self.subTest(nlog=nlog):
                r = flashresult.classify_readback(readback(nlog=nlog))
                self.assertEqual((r['kind'], r['completed'], r['cap_ok']), ('E311', True, False))
        self.assertEqual(self.kind(readback(nlog=0), need_blocks=0), 'OK')

    def test_validated_refusal_is_e320_only_with_a_zero_erase_word(self):
        for code in sorted(c for c in basegate.GATE_CODES if c not in (1, 0x9A7E0B5E)):
            with self.subTest(code=hex(code)):
                r = flashresult.classify_readback(readback(result=code, gate=code))
                self.assertEqual((r['kind'], r['completed']), ('E320', True))
                self.assertEqual(r['verdict']['result'], code)
                for erase in (1, 2, 0x80000000, 0xFFFFFFFF):
                    r = flashresult.classify_readback(readback(result=code, gate=code, erase=erase))
                    self.assertEqual((r['kind'], r['completed']), ('E321', False))

    def test_unreadable_recovery_pages_are_a_validated_refusal(self):
        # issue #40: 0xDEAD0013 is a known gate refusal (F212), validated exactly like the others
        r = flashresult.classify_readback(readback(result=0xDEAD0013, gate=0xDEAD0013))
        self.assertEqual((r['kind'], r['completed'], r['verdict']['result']), ('E320', True, 0xDEAD0013))
        self.assertEqual(r['verdict']['meaning'], 'the recovery system has unreadable pages')
        self.assertEqual(DEVICE_RESULT_CODES[0xDEAD0013][0], 'F212')
        r = flashresult.classify_readback(readback(result=0xDEAD0013, gate=0xDEAD0013, erase=1))
        self.assertEqual((r['kind'], r['completed']), ('E321', False))

    def test_refusal_needs_identical_top_level_and_complete_block(self):
        for raw in (readback(result=0xDEAD0009, gate=0xDEAD0008), readback(result=0xDEAD0008, gate=1),
                    readback(result=0xDEAD0008, gate=0xDEAD0008, done=0),
                    readback(result=0xDEAD0008, gate=0xDEAD0008, magic=0xEEEEEEEE),
                    readback(result=0xDEAD0014, gate=0xDEAD0014)):
            with self.subTest(raw=raw[:72].hex()):
                r = flashresult.classify_readback(raw)
                self.assertEqual((r['kind'], r['completed'], r['fcode']), ('E310', False, 'F000'))
                self.assertNotIn('nothing written', r['name'])

    def test_gate_one_aborts_are_finished_failures(self):
        for code in range(0xDEAD0001, 0xDEAD0007):
            with self.subTest(code=hex(code)):
                r = flashresult.classify_readback(readback(result=code))
                self.assertEqual((r['kind'], r['completed']), ('E310', True))
                self.assertEqual(r['fcode'], DEVICE_RESULT_CODES[code][0])
                r = flashresult.classify_readback(readback(result=code, gate=0))
                self.assertEqual((r['kind'], r['completed']), ('E310', False))

    def test_missing_short_poisoned_and_blank_evidence_is_unknown(self):
        poisoned = b'\xee' * 128 + bytes(896)
        for raw in (b'', b'short', readback(length=1023), bytes(1024), poisoned, b'\xee' * 1024):
            with self.subTest(length=len(raw), head=raw[:4].hex()):
                r = flashresult.classify_readback(raw)
                self.assertFalse(r['completed'])
                self.assertFalse(r['ok'])
                self.assertIn(r['kind'], ('E302', 'E310'))
                self.assertEqual(r['length'], min(len(raw), 1024))
        self.assertEqual(self.kind(readback(length=1023)), 'E302')
        with self.assertRaises(ValueError):
            flashresult.parse_debug(b'\0' * 1023)

    def test_reads_only_the_first_kilobyte_and_accepts_any_buffer(self):
        raw = readback()
        self.assertEqual(self.kind(raw + b'\xee' * 64), 'OK')
        self.assertEqual(self.kind(bytearray(raw)), 'OK')
        self.assertEqual(self.kind(memoryview(raw)), 'OK')

    def test_need_blocks_is_the_production_capacity(self):
        self.assertEqual(flashresult.NEED_BLOCKS, 768)
        from diskos_installer import imagebuild
        self.assertEqual(imagebuild.IMG_SIZE // (128 * 1024), flashresult.NEED_BLOCKS)

    def test_rule_module_is_pure(self):
        """No host, USB, subprocess or file access in the rule or the two modules it uses."""
        allowed = {'flashresult.py': {'struct', '.basegate', '.errors'},
                   'basegate.py': {'hashlib', 'struct'}, 'errors.py': set()}
        for name, want in allowed.items():
            with self.subTest(module=name):
                tree = ast.parse((PKG / name).read_text(encoding='ascii'))
                got = set()
                for node in ast.walk(tree):
                    if isinstance(node, ast.Import):
                        got.update(a.name for a in node.names)
                    elif isinstance(node, ast.ImportFrom) and node.module is None:
                        got.update('.' * node.level + a.name for a in node.names)
                    elif isinstance(node, ast.ImportFrom):
                        got.add('.' * node.level + node.module)
                    elif isinstance(node, ast.Call) and getattr(node.func, 'id', None) == 'open':
                        if name == 'flashresult.py':
                            self.fail('flashresult opens a file')
                self.assertTrue(got <= want, got - want)


if __name__ == '__main__':
    unittest.main()
