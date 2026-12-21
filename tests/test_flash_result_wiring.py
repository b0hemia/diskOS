# SPDX-License-Identifier: GPL-3.0-or-later
"""The desktop flasher takes every flash outcome from the shared production result rule (flashresult.py).

It drives flasher.flash with a stubbed usbboot child. The rule itself is tested in tests/test_flash_result.py.
"""
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from diskos_installer import bundle, flasher, flashresult  # noqa: E402
from test_flash_result import readback  # noqa: E402


class FlasherUsesSharedRule(unittest.TestCase):
    """Desktop wiring: flasher.flash classifies the readback with flashresult.classify_readback."""

    def setUp(self):
        self.flasher, self.bundle = flasher, bundle

    def run_flash(self, raw):
        flasher = self.flasher

        class Child:
            def wait(self, timeout):
                return 1

        def start(cmd, **kwargs):
            Path(cmd[-1]).write_bytes(raw)
            return Child()

        patches = [mock.patch.object(flasher, 'preflight'),
                   mock.patch.object(flasher, '_writer_descriptor', return_value=(768, 1)),
                   mock.patch.object(flasher, '_start_child', side_effect=start),
                   mock.patch.object(flasher, '_kill_child'),
                   mock.patch.object(self.bundle, 'native', return_value='unused'),
                   mock.patch.object(self.bundle, 'native_env', return_value={}),
                   mock.patch.object(flasher.basegate, 'build_plan', return_value=b'plan'),
                   mock.patch.object(flasher, '_sleep_inhibited'),
                   mock.patch.object(flashresult, 'classify_readback', wraps=flashresult.classify_readback)]
        with tempfile.TemporaryDirectory() as tmp:
            image = Path(tmp) / 'image'
            image.write_bytes(b'hsqs')
            for p in patches:
                p.start()
            try:
                spy = flashresult.classify_readback
                try:
                    out = flasher.flash(str(image), '257')
                except flasher.FlashError as e:
                    out = e
                return out, spy
            finally:
                for p in reversed(patches):
                    p.stop()

    def test_each_outcome_comes_from_the_shared_rule(self):
        flasher = self.flasher
        cases = ((readback(), None), (readback(nlog=580), 'E311'), (readback(result=0xDEAD0003), 'E310'),
                 (readback(result=0xDEAD0008, gate=0xDEAD0008), 'E320'),
                 (readback(result=0xDEAD0008, gate=0xDEAD0008, erase=1), 'E321'), (b'short', 'E302'))
        for raw, code in cases:
            with self.subTest(code=code):
                out, spy = self.run_flash(raw)
                spy.assert_called_once()
                self.assertEqual(bytes(spy.call_args.args[0]), raw[:1024])
                self.assertEqual(spy.call_args.args[1], flasher.IMG_SIZE // (128 * 1024))
                if code is None:
                    self.assertIsInstance(out, dict)
                    self.assertEqual(out['result'], 0x600DF10C)
                elif code == 'E320':
                    self.assertIsInstance(out, flasher.BaseRefused)
                else:
                    self.assertIsInstance(out, flasher.FlashError)
                    self.assertNotIsInstance(out, flasher.BaseRefused)
                    self.assertEqual(out.code, code)


if __name__ == '__main__':
    unittest.main()
