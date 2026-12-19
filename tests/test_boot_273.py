# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the V2.73 PID-based launcher without shipping a FiiO script."""
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock

from diskos_installer import imagebuild as ib


# Small representative input with the two legacy debug launch sites.
SCRIPT = b'''PLAYER_BINARY=mq_player
if [ "$COREDUMP_FLAG" = 1 ]; then PLAYER_BINARY=/usr/data/mq_player; fi
if mkdir -p -m 0700 /run/example; then :; fi
start_fiio() {
    local startup_reason=${1:-boot}
    if [ "$COREDUMP_FLAG" = 1 ]; then
        /usr/data/mq_ui &
    else
        FIIO_UI_STARTUP_REASON="$startup_reason" mq_ui &
        PID_UI=$!
        sleep 2
        "$PLAYER_BINARY" &
        PID_PLAYER=$!
    fi
}
'''


class Boot273Tests(unittest.TestCase):
    def setUp(self):
        with mock.patch.object(ib, '_INIT_273_SHA256', hashlib.sha256(SCRIPT).hexdigest()):
            self.patched = ib._patched_boot_bytes(SCRIPT)
        ib._check_boot_script_output(self.patched, self.patched)

    def test_refuse_unpinned_input_and_modified_output(self):
        with self.assertRaises(ib.BuildError):
            ib._patched_boot_bytes(SCRIPT + b'\n')
        with self.assertRaises(ib.BuildError):
            ib._check_boot_script_output(self.patched + b'\n/usr/data/mq_ui &\n', self.patched)

    @unittest.skipIf(os.name == 'nt', 'requires a POSIX shell')
    def test_first_start_app_return_and_crash_restart(self):
        # Use real child processes, keeping their files inside a private directory.
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        for name in ('mq_ui', 'mq_player'):
            child = root / name
            child.write_text('#!/bin/sh\necho diskos-' + name + '\n')
            child.chmod(0o755)
        launcher = root / 'launcher'
        launcher.write_text('#!/bin/sh\n[ -f .diskos_launch_token ] && [ "$1" = ./mq_ui ] || exit 1\n'
                            'echo "verified-$$"\ntouch .diskos_launched\n')
        launcher.chmod(0o755)
        script = self.patched.decode().replace('/usr/data/', './').replace('/tmp/.diskos_', './.diskos_')
        script = script.replace(ib._LAUNCHER, './launcher')
        script = script[script.index('PLAYER_BINARY=mq_player\n'):]
        script = script.replace(ib._SELECTED_HELPER, 'selected').replace('/run/example', './requests')
        shell = '''
unset PID_UI
COREDUMP_FLAG=1
selected() { test "$select" = diskos; }
sleep() { wait "$PID_UI"; }
mq_ui() { echo stock-ui; }
mq_player() { echo stock-player; }
''' + script + '''
start_fiio "$1"; first_pid=$PID_UI; wait "$PID_PLAYER"
start_fiio; wait "$PID_PLAYER"
'''
        stock = 'stock-ui\nstock-player\n'
        for select, ready, reason, first in (
                ('diskos', False, 'boot', stock), ('stock', True, 'boot', stock),
                ('diskos', True, 'third_party_return', stock),
                ('diskos', True, 'boot', 'diskos-mq_ui\ndiskos-mq_player\n')):
            with self.subTest(select=select, ready=ready, reason=reason):
                flag = root / '.diskos_ready'
                if ready:
                    flag.touch()
                elif flag.exists():
                    flag.unlink()
                result = subprocess.check_output(['sh', '-c', shell, 'sh', reason], cwd=root,
                                                 env=dict(os.environ, select=select), text=True, timeout=5)
                self.assertEqual(result, first + stock)

        (root / '.diskos_run').write_text('BUILD=trial\n')
        (root / '.diskos_ready').touch()
        for select, reason in [('diskos', 'boot'), ('stock', 'boot'), ('diskos', 'third_party_return')]:
            with self.subTest(select=select, reason=reason):
                marker = root / '.diskos_launched'
                marker.unlink(missing_ok=True)
                out = subprocess.check_output(['sh', '-c', shell + 'echo "$first_pid"\n', 'sh', reason],
                                              cwd=root, env=dict(os.environ, select=select), text=True, timeout=5)
                lines = out.splitlines()
                if select == 'diskos' and reason == 'boot':
                    self.assertEqual(lines[:4], ['verified-' + lines[4], 'diskos-mq_player', 'stock-ui', 'stock-player'])
                    self.assertTrue(marker.exists())
                else:
                    self.assertEqual(lines[:4], stock.splitlines() * 2)
                    self.assertFalse(marker.exists())
                self.assertFalse((root / '.diskos_launch_token').exists())
