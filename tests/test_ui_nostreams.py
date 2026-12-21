# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
"""A windowed exe (console=False) gives a spawn child sys.stdout/stderr/stdin = None before any log is installed.
The modules the OTA download worker imports must load and run without a terminal then."""
import multiprocessing
import os
import stat
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ENV = dict(os.environ, PYTHONPATH=ROOT + os.pathsep + os.environ.get('PYTHONPATH', ''))

NONE_STREAMS = (
    "import sys\n"
    "sys.stdin = sys.stdout = sys.stderr = None\n"
    "import diskos_installer.otaset, diskos_installer.ui as ui\n"
    "assert ui._TTY is False\n"
    "ui.info('x'); ui.warn('x'); ui.err('x'); ui.ok('x'); ui.step('x')\n"
    "b = ui.Bar('x', 10); b.update(5); b.done()\n"
    "h = ui.Heartbeat('x'); h.tick(); h.stop()\n"
    "assert ui.confirm('x', True) is True\n"
)

class NoStreamsTest(unittest.TestCase):
    def test_import_and_use_with_none_streams(self):
        done = subprocess.run([sys.executable, '-c', NONE_STREAMS], env=ENV, cwd=ROOT,
                              capture_output=True, text=True, timeout=60)
        self.assertEqual(done.returncode, 0, done.stderr)

    @unittest.skipIf(os.name == 'nt', 'uses a POSIX wrapper to close the standard fds')
    def test_spawn_child_with_closed_std_fds_imports_otaset(self):
        # Python starts with sys.stdout/stderr/stdin = None when fds 0-2 are closed, like a windowed exe.
        code = (
            "import importlib, multiprocessing, sys\n"
            "ctx = multiprocessing.get_context('spawn')\n"
            "ctx.set_executable(sys.argv[1])\n"
            "p = ctx.Process(target=importlib.import_module, args=('diskos_installer.otaset',))\n"
            "p.start(); p.join(60)\n"
            "if p.exitcode is None:\n"
            "    p.kill(); p.join()\n"
            "    sys.exit(99)\n"
            "sys.exit(p.exitcode)\n")
        with tempfile.TemporaryDirectory() as tmp:
            wrapper = os.path.join(tmp, 'pyclosed')
            with open(wrapper, 'w') as fh:
                fh.write('#!/bin/sh\nexec "%s" "$@" <&- >&- 2>&-\n' % sys.executable)
            os.chmod(wrapper, os.stat(wrapper).st_mode | stat.S_IXUSR)
            done = subprocess.run([sys.executable, '-c', code, wrapper], env=ENV, cwd=ROOT,
                                  capture_output=True, text=True, timeout=120)
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)

if __name__ == '__main__':
    unittest.main()
