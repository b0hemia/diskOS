# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
"""V2.73 boot hook, packet 1: patch()/validate() on a synthetic stand-in with V2.73's start_fiio structure.

The stand-in is written here (it is NOT FiiO's script). The opt-in test runs the real research copy when
DISKOS_FW273_INIT points at it. Behavioural tests run the patched start_fiio under /bin/sh with the absolute paths
rewritten into a temp dir and stub binaries, and check which process the watched PID is.
"""
import hashlib
import os
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

STAND_IN = b"""#!/bin/sh
COREDUMP_FLAG="0"
PLAYER_BINARY=mq_player
APP_REQUEST=/run/fiio-apps/launch

start_fiio() {
    local startup_reason=${1:-boot}
    if [ "$COREDUMP_FLAG" = "1" ]; then
        FIIO_UI_STARTUP_REASON="$startup_reason" /usr/data/mq_ui 2>/dev/null &
        PID_UI=$!
        sleep 2
        "$PLAYER_BINARY" 2>/dev/null &
        PID_PLAYER=$!
    else
        FIIO_UI_STARTUP_REASON="$startup_reason" mq_ui &
        PID_UI=$!
        sleep 2
        "$PLAYER_BINARY" &
        PID_PLAYER=$!
    fi
}

stop_fiio() {
    kill -KILL "$PID_PLAYER" "$PID_UI" 2>/dev/null
    wait "$PID_PLAYER" 2>/dev/null
    wait "$PID_UI" 2>/dev/null
    killall -9 udhcpc wpa_supplicant curl wget bluetoothd bluealsa brcm_patchram_plus 2>/dev/null
}

run_third_party_app() {
    stop_fiio handover
    rm -f "$APP_REQUEST"
    start_fiio third_party_return
}

wait_for_app_request() {
    local checks_left=$1
    while [ "$checks_left" -gt 0 ] && [ ! -f "$APP_REQUEST" ]; do
        usleep 100000
        checks_left=$((checks_left - 1))
    done
}

start_fiio
wait_for_app_request 30
while true; do
    if [ -f "$APP_REQUEST" ]; then
        run_third_party_app
    fi

    failed_process=
    if ! kill -0 "$PID_UI" 2>/dev/null; then
        failed_process=mq_ui
        echo 0 > /sys/bus/platform/drivers/pwm-backlight/backlight/backlight/backlight/brightness
    elif ! kill -0 "$PID_PLAYER" 2>/dev/null; then
        failed_process=mq_player
    fi

    if [ -n "$failed_process" ]; then
        echo "restarting" >> /usr/data/fiio/log/process_failed.txt
        stop_fiio crash
        if [ "$COREDUMP_FLAG" = "1" ]; then
            exit 0
        fi
        start_fiio
    fi
    wait_for_app_request 10
done
"""
STAND_IN_SHA = hashlib.sha256(STAND_IN).hexdigest()


def mod():
    from diskos_installer import boothook273
    return boothook273


class Structure(unittest.TestCase):
    def test_import_and_pin(self):
        m = mod()
        self.assertEqual(len(m.KNOWN_FIIO_INIT_273_SHA256), 64)
        self.assertEqual(m.KNOWN_FIIO_INIT_273_SHA256[:8], "1bb422dc")

    def test_patch_inserts_block_once_and_strips_back(self):
        m = mod()
        out = m.patch(STAND_IN, known=STAND_IN_SHA)
        self.assertNotEqual(out, STAND_IN)
        self.assertEqual(out.count(m.BEGIN.encode()), 1)
        self.assertEqual(out.count(m.END.encode()), 1)
        b = out.index(m.BEGIN.encode())
        e = out.index(m.END.encode()) + len(m.END) + 1
        rest = out[:b] + out[e:]
        b = rest.index(m.LOOP_BEGIN.encode())
        e = rest.index(m.LOOP_END.encode()) + len(m.LOOP_END) + 1
        rest = rest[:b] + rest[e:]
        self.assertEqual(rest.count(m.LIGHT_INSERT.encode()), 1)
        rest = rest.replace(m.LIGHT_INSERT.encode(), m.LIGHT_ANCHOR.encode(), 1)
        b = rest.index(m.TOP_BEGIN.encode())
        e = rest.index(m.TOP_END.encode()) + len(m.TOP_END) + 1
        self.assertEqual(rest[:b] + rest[e:], STAND_IN)
        m.validate(out, known=STAND_IN_SHA)

    def test_refuses_wrong_hash(self):
        m = mod()
        with self.assertRaises(Exception) as c:
            m.patch(STAND_IN + b"# x\n", known=STAND_IN_SHA)
        self.assertEqual(getattr(c.exception, "code", None), "E227")

    def test_refuses_missing_and_duplicate_anchor(self):
        m = mod()
        anchor = m.ANCHOR.encode()
        for bad in (STAND_IN.replace(anchor, b"start_fiio() {\n"), STAND_IN + anchor):
            with self.assertRaises(Exception) as c:
                m.patch(bad, known=hashlib.sha256(bad).hexdigest())
            self.assertEqual(getattr(c.exception, "code", None), "E227")

    def test_validate_rejects_tampering(self):
        m = mod()
        out = m.patch(STAND_IN, known=STAND_IN_SHA)
        cases = {
            "unpatched": STAND_IN,
            "twice": out.replace(m.ANCHOR.encode(), m.ANCHOR.encode() + out[out.index(m.BEGIN.encode()):out.index(m.END.encode()) + len(m.END)], 1),
            "kill": out.replace(b"        return 0\n", b"        kill -9 $PID_UI\n        return 0\n", 1),
            "no apps guard": out.replace(b' && [ "$startup_reason" != third_party_return ]', b""),
            "stock edit": out.replace(b"stop_fiio() {", b"stop_fiio() { :"),
            "crlf": out.replace(b"\n", b"\r\n"),
        }
        for name, bad in cases.items():
            with self.subTest(name):
                with self.assertRaises(Exception) as c:
                    m.validate(bad, known=STAND_IN_SHA)
                self.assertEqual(getattr(c.exception, "code", None), "E228")

    def test_refuses_missing_and_duplicate_loop_anchor(self):
        m = mod()
        anchor = m.LOOP_ANCHOR.encode()
        for bad in (STAND_IN.replace(anchor, b"        stop_fiio\n"), STAND_IN.replace(anchor, anchor + anchor)):
            with self.assertRaises(Exception) as c:
                m.patch(bad, known=hashlib.sha256(bad).hexdigest())
            self.assertEqual(getattr(c.exception, "code", None), "E227")

    def test_validate_rejects_partial_and_malformed_ui_only_recovery(self):
        m = mod()
        out = m.patch(STAND_IN, known=STAND_IN_SHA)
        loop = (m.LOOP_BLOCK + m.LOOP_ANCHOR).encode()
        self.assertEqual(out.count(loop), 1)
        cases = {
            "no loop block": out.replace(loop, m.LOOP_ANCHOR.encode()),
            "loop twice": out.replace(loop, m.LOOP_BLOCK.encode() + loop),
            "loop after stop": out.replace(loop, m.LOOP_ANCHOR.encode() + m.LOOP_BLOCK.encode()),
            "no continue": out.replace(b"                continue\n", b"                :\n"),
            "no player check": out.replace(b'if kill -0 "$PID_PLAYER" 2>/dev/null; then', b"if true; then"),
            "no ownership check": out.replace(b' && [ "$_dk_own" = 1 ]', b""),
            "stop in loop": out.replace(b"                _dk_only=1\n", b"                stop_fiio crash\n                _dk_only=1\n"),
            "no status": out.replace(b'            wait "$PID_UI" 2>/dev/null\n', b""),
            "latch dropped": out.replace(b'[ "$_dk_go" = 1 ] || _dk_latch=1', b":"),
            "unchecked fail write": out.replace(b" > /tmp/.diskos_ui_fail || _dk_go=0", b" > /tmp/.diskos_ui_fail"),
            "unchecked t0 write": out.replace(b" > /tmp/.diskos_ui_t0 || _dk_go=0", b" > /tmp/.diskos_ui_t0"),
            "unchecked token": out.replace(b"if ( : > /tmp/.diskos_launch_token ); then", b": > /tmp/.diskos_launch_token\n if true; then"),
            "slow player": out.replace(b"/usr/bin/mq_player &", b"/usr/data/mq_player &", 1),
        }
        for name, bad in cases.items():
            with self.subTest(name):
                self.assertNotEqual(bad, out)
                with self.assertRaises(Exception) as c:
                    m.validate(bad, known=STAND_IN_SHA)
                self.assertEqual(getattr(c.exception, "code", None), "E228")

    def test_backlight_refusals(self):
        m = mod()
        anchor, guard = m.LIGHT_ANCHOR.encode(), m.LIGHT_INSERT.encode()
        for bad in (STAND_IN.replace(anchor, b""), STAND_IN + anchor):
            with self.assertRaises(m.BuildError) as c:
                m.patch(bad, known=hashlib.sha256(bad).hexdigest())
            self.assertEqual(c.exception.code, "E227")
        out = m.patch(STAND_IN, known=STAND_IN_SHA)
        for variant in (anchor, guard * 2, guard.replace(anchor, b""), guard.replace(b"        fi\n", b""),
                        guard.replace(b' || ! kill -0 "$PID_PLAYER" 2>/dev/null', b""),
                        guard.replace(m.LIGHT_END.encode(), b""), anchor + guard.replace(anchor, b"")):
            with self.subTest(variant=variant), self.assertRaises(m.BuildError) as c:
                m.validate(out.replace(guard, variant), known=STAND_IN_SHA)
            self.assertEqual(c.exception.code, "E228")


    def test_shell_syntax(self):
        m = mod()
        out = m.patch(STAND_IN, known=STAND_IN_SHA)
        r = subprocess.run(["/bin/sh", "-n"], input=out, capture_output=True)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_block_has_no_process_control(self):
        m = mod()
        out = m.patch(STAND_IN, known=STAND_IN_SHA).decode()
        blk = out[out.index(m.BEGIN):out.index(m.END)]
        for form in m._SUPERVISOR_FORMS:
            self.assertEqual(blk.count(form), 1)
            blk = blk.replace(form, "")
        for word in ("kill", "pkill", "killall", "wait", "exec", "fiio-apps", "--app", "run_third_party_app", "$("):
            self.assertNotIn(word, blk.replace("$((", ""))


class Behaviour(unittest.TestCase):
    """Run the patched start_fiio for real with paths redirected into a temp dir."""

    def setUp(self):
        self.d = tempfile.mkdtemp(prefix="hook273-")
        for sub in ("opt/bin", "usr/data", "tmp", "bin", "etc"):
            os.makedirs(os.path.join(self.d, sub))
        self.log = os.path.join(self.d, "log")

    def stub(self, rel, tag, body=None):
        p = os.path.join(self.d, rel)
        with open(p, "w") as f:
            f.write("#!/bin/sh\necho %s $$ \"$FIIO_UI_STARTUP_REASON\" >> %s\n%s\n" % (tag, self.log, body or "exec sleep 5"))
        os.chmod(p, 0o755)

    def run_hook(self, ready=True, selected=True, reason=None, coredump="0"):
        m = mod()
        out = m.patch(STAND_IN, known=STAND_IN_SHA).decode()
        out = out.replace("/opt/diskos/bin", self.d + "/opt/bin").replace("/opt/diskos", self.d + "/opt").replace("/usr/data", self.d + "/usr/data").replace("/tmp/.diskos_ready", self.d + "/tmp/ready").replace("/tmp/.diskos_", self.d + "/tmp/.diskos_").replace("/proc/uptime", self.d + "/uptime").replace("/etc/diskos_manifest", self.d + "/etc/manifest")
        # keep only start_fiio and report which process the watched PID is
        head = out[:out.index("stop_fiio() {")].replace("sleep 2", "sleep 0")
        self.stub("opt/bin/diskos-selected", "sel", "exit 0" if selected else "exit 1")
        self.stub("usr/data/mq_ui", "diskos-ui")
        self.stub("usr/data/mq_player", "diskos-player")
        self.stub("bin/mq_ui", "stock-ui")
        self.stub("bin/mq_player", "stock-player")
        if ready:
            open(os.path.join(self.d, "tmp/ready"), "w").close()
        script = head.replace('COREDUMP_FLAG="0"', 'COREDUMP_FLAG="%s"' % coredump) + \
            'start_fiio %s\nsleep 1\necho PIDUI $PID_UI >> %s\nkill -0 $PID_UI && echo ALIVE >> %s\nkill $PID_UI $PID_PLAYER 2>/dev/null\n' % (reason or "", self.log, self.log)
        env = dict(os.environ, PATH=self.d + "/bin:" + os.environ["PATH"])
        subprocess.run(["/bin/sh", "-c", script], env=env, timeout=20, capture_output=True)
        lines = []
        if os.path.exists(self.log):
            with open(self.log) as f:
                lines = f.read().split("\n")
        return {l.split()[0]: l.split()[1:] for l in lines if l.strip()}

    def test_diskos_launch_is_the_watched_pid(self):
        r = self.run_hook()
        self.assertIn("diskos-ui", r)
        self.assertEqual(r["diskos-ui"][0], r["PIDUI"][0])  # the process that ran mq_ui IS $PID_UI
        self.assertIn("ALIVE", r)
        self.assertEqual(r["diskos-ui"][1], "boot")
        self.assertNotIn("stock-ui", r)

    def test_not_ready_or_not_selected_is_stock(self):
        for kw in ({"ready": False}, {"selected": False}):
            with self.subTest(kw):
                self.setUp()
                r = self.run_hook(**kw)
                self.assertIn("stock-ui", r)
                self.assertNotIn("diskos-ui", r)

    def test_apps_return_is_stock(self):
        r = self.run_hook(reason="third_party_return")
        self.assertIn("stock-ui", r)
        self.assertNotIn("diskos-ui", r)

    def test_coredump_site_gated(self):
        r = self.run_hook(ready=False, coredump="1")
        self.assertNotIn("diskos-ui", r)
        self.assertIn("stock-ui", r)
        self.setUp()
        r = self.run_hook(ready=True, coredump="1")
        self.assertIn("diskos-ui", r)


class Guard(unittest.TestCase):
    """Crash guard: text checks on the block and a shell simulation of repeated start_fiio entries."""

    def setUp(self):
        self.d = tempfile.mkdtemp(prefix="guard273-")
        for sub in ("opt/bin", "usr/data", "tmp", "bin", "etc"):
            os.makedirs(os.path.join(self.d, sub))
        self.log = os.path.join(self.d, "log")

    def block(self):
        m = mod()
        return m.BLOCK

    def test_guard_text(self):
        b = self.block()
        for line in mod()._GUARD_LINES:
            self.assertIn(line, b)
        self.assertEqual(mod()._NORMAL_RUN_SECS, 30)
        self.assertEqual(mod()._HASH_BOUND_SECS, 10)
        self.assertEqual(mod()._MAX_FAILS, 2)
        self.assertIn("[ -L /tmp/.diskos_ui_t0 ]", b)
        self.assertIn("/proc/uptime", b)

    def test_guard_state_is_tmp_only(self):
        for tok in self.block().replace("\n", " ").split():
            if tok.startswith("/tmp/") or "/tmp/" in tok:
                continue
            self.assertFalse(tok.startswith("/var") or tok.startswith("/usr/data/.") or tok.startswith("/etc/diskos_ui"), tok)
        self.assertNotIn(" > /usr", self.block())
        self.assertNotIn(" > /opt", self.block())
        self.assertNotIn("> /etc", self.block())

    def test_validate_rejects_missing_guard_line(self):
        m = mod()
        out = m.patch(STAND_IN, known=STAND_IN_SHA)
        for line in m._GUARD_LINES:
            bad = out.replace(line.encode(), b"true", 1)
            with self.assertRaises(Exception) as c:
                m.validate(bad, known=STAND_IN_SHA)
            self.assertEqual(getattr(c.exception, "code", None), "E228", line)

    def stub(self, rel, tag, body=None):
        p = os.path.join(self.d, rel)
        with open(p, "w") as f:
            f.write("#!/bin/sh\necho %s $$ >> %s\n%s\n" % (tag, self.log, body or "exit 1"))
        os.chmod(p, 0o755)

    def sim(self, shell, uptimes, verified=True, longrun_at=()):
        """Enter start_fiio once per uptime value; return the list of started UI tags in order."""
        out = mod().patch(STAND_IN, known=STAND_IN_SHA).decode()
        for a, b in (("/opt/diskos/bin", "/opt/bin"), ("/opt/diskos", "/opt"), ("/usr/data", "/usr/data"),
                     ("/tmp/.diskos_ready", "/tmp/ready"), ("/tmp/.diskos_", "/tmp/.diskos_"),
                     ("/proc/uptime", "/uptime"), ("/etc/diskos_manifest", "/etc/manifest")):
            out = out.replace(a, self.d + b)
        head = out[:out.index("stop_fiio() {")].replace("sleep 2", "sleep 0")
        for rel, tag in (("usr/data/mq_player", "dplayer"), ("bin/mq_player", "splayer")):
            self.stub(rel, tag, "exit 0")
        self.stub("opt/bin/diskos-selected", "sel", "exit 0")
        self.stub("usr/data/mq_ui", "first")
        self.stub("opt/mq_ui", "retry")
        self.stub("bin/mq_ui", "stock")
        open(os.path.join(self.d, "tmp/ready"), "w").close()
        with open(os.path.join(self.d, "opt/mq_ui"), "rb") as fh:
            sha = hashlib.sha256(fh.read()).hexdigest()
        with open(os.path.join(self.d, "etc/manifest"), "w") as f:
            f.write("VERSION=1\nSHA256=%s\n" % (sha if verified else "0" * 64))
        calls = "".join('echo "%s.5 1" > %s/uptime\nstart_fiio\nsleep 0.15\n_dk_ui_exited=1\n' % (u, self.d) for u in uptimes)
        env = dict(os.environ, PATH=self.d + "/bin:" + os.environ["PATH"])
        subprocess.run([shell, "-c", head + calls], env=env, timeout=25, capture_output=True)
        with open(self.log) as f:
            return [l.split()[0] for l in f.read().split("\n") if l.split() and l.split()[0] in ("first", "retry", "stock")]

    def shells(self):
        out = ["/bin/sh"]
        for b in ("/usr/bin/busybox", "/bin/busybox"):
            if os.path.exists(b):
                out.append(("busybox", b))
                break
        return out

    def each(self, fn):
        for sh in self.shells():
            with self.subTest(sh=sh):
                self.setUp()
                if isinstance(sh, tuple):
                    w = os.path.join(self.d, "bbsh")
                    with open(w, "w") as f:
                        f.write("#!/bin/sh\nexec %s sh \"$@\"\n" % sh[1])
                    os.chmod(w, 0o755)
                    sh = w
                fn(sh)

    def test_two_fast_crashes_then_stock(self):
        self.each(lambda sh: self.assertEqual(self.sim(sh, (100, 101, 102, 103)), ["first", "retry", "stock", "stock"]))

    def test_long_run_resets_count(self):
        self.each(lambda sh: self.assertEqual(self.sim(sh, (100, 101, 140, 141, 142)), ["first", "retry", "retry", "retry", "stock"]))

    def test_failed_verification_is_stock_at_once(self):
        self.each(lambda sh: self.assertEqual(self.sim(sh, (100, 101, 102), verified=False), ["first", "stock", "stock"]))

    def test_symlinked_state_is_stock(self):
        def f(sh):
            os.symlink(self.d + "/elsewhere", self.d + "/tmp/.diskos_ui_t0")
            self.assertEqual(self.sim(sh, (100,)), ["stock"])
            self.assertFalse(os.path.exists(self.d + "/elsewhere"))
        self.each(f)


class OtaBranch(unittest.TestCase):
    """Packet 2b: OTA launcher as the watched PID, bounded supervisor. Short bound via text substitution (test only)."""

    BOUND = 1
    setUp = Guard.setUp
    stub = Guard.stub
    shells = Guard.shells
    each = Guard.each

    def run_ota(self, shell, run=True, symlink=False, launcher="hang", build="trial", ex=True, hold=1.3):
        out = mod().patch(STAND_IN, known=STAND_IN_SHA).decode()
        out = out.replace("-lt 15 ]", "-lt %d ]" % self.BOUND)
        for a, b in (("/opt/diskos/bin", "/opt/bin"), ("/opt/diskos", "/opt"), ("/usr/data", "/usr/data"),
                     ("/tmp/.diskos_ready", "/tmp/ready"), ("/tmp/.diskos_", "/tmp/.diskos_"),
                     ("/proc/uptime", "/uptime"), ("/etc/diskos_manifest", "/etc/manifest")):
            out = out.replace(a, self.d + b)
        head = out[:out.index("stop_fiio() {")].replace("sleep 2", "sleep 0")
        self.stub("usr/data/mq_player", "dplayer", "exec sleep 20")
        self.stub("opt/bin/diskos-selected", "sel", "exit 0")
        self.stub("usr/data/mq_ui", "first", "exec sleep 20")
        self.stub("bin/mq_ui", "stock", "exec sleep 20")
        body = "touch %s/tmp/.diskos_launched; exec sleep 20" % self.d if launcher == "ok" else "exec sleep 20"
        self.stub("opt/bin/diskos-launch", "launch", body)
        if not ex:
            os.chmod(self.d + "/opt/bin/diskos-launch", 0o644)
        open(os.path.join(self.d, "tmp/ready"), "w").close()
        if run:
            tgt = self.d + ("/tmp/real_run" if symlink else "/tmp/.diskos_run")
            with open(tgt, "w") as f:
                f.write("VERSION=1\nBUILD=%s\n" % build)
            if symlink:
                os.symlink(tgt, self.d + "/tmp/.diskos_run")
        script = head + ('echo "100.5 1" > %s/uptime\nstart_fiio\necho PIDUI $PID_UI >> %s\n'
                         'echo PIDPL $PID_PLAYER >> %s\nsleep %s\n'
                         'kill -0 $PID_UI 2>/dev/null && echo ALIVE >> %s\nkill -0 $PID_PLAYER 2>/dev/null && echo PLAYER >> %s\n'
                         'kill $PID_UI $PID_PLAYER 2>/dev/null\n'
                         % (self.d, self.log, self.log, hold, self.log, self.log))
        env = dict(os.environ, PATH=self.d + "/bin:" + os.environ["PATH"])
        subprocess.run([shell, "-c", script], env=env, timeout=25, capture_output=True)
        with open(self.log) as f:
            r = {l.split()[0]: l.split()[1:] for l in f.read().split("\n") if l.strip()}
        r["token"] = os.path.exists(self.d + "/tmp/.diskos_launch_token")
        return r

    def test_ota_launcher_is_watched_pid_and_survives_when_launched(self):
        def f(sh):
            r = self.run_ota(sh, launcher="ok")
            self.assertEqual(r["launch"][0], r["PIDUI"][0])
            self.assertTrue(r["token"])
            self.assertIn("ALIVE", r)
            self.assertIn("PLAYER", r)
            self.assertNotIn("first", r)
        self.each(f)

    def test_hung_launcher_is_revoked_and_killed_alone(self):
        def f(sh):
            r = self.run_ota(sh, launcher="hang")
            self.assertEqual(r["launch"][0], r["PIDUI"][0])
            self.assertFalse(r["token"])
            self.assertNotIn("ALIVE", r)
            self.assertIn("PLAYER", r)
        self.each(f)

    def test_no_run_file_is_flashed_launch(self):
        def f(sh):
            for kw in ({"run": False}, {"symlink": True}, {"build": "flashed"}, {"ex": False}):
                self.setUp()
                r = self.run_ota(sh, hold=0.15, **kw)
                self.assertIn("first", r, kw)
                self.assertNotIn("launch", r, kw)
                self.assertFalse(r["token"], kw)
                self.assertIn("ALIVE", r, kw)
        self.each(f)

    def test_validate_rejects_extra_kill_and_missing_ota_line(self):
        m = mod()
        out = m.patch(STAND_IN, known=STAND_IN_SHA)
        bad = [out.replace(b"        return 0\n", b'        kill -9 "$PID_PLAYER"\n        return 0\n', 1)]
        bad += [out.replace(line.encode(), b"true", 1) for line in m._OTA_LINES]
        bad.append(out.replace(b'kill -9 "$_dk_lp" 2>/dev/null', b'kill -9 "$PID_PLAYER" 2>/dev/null', 1))
        for b in bad:
            with self.assertRaises(Exception) as c:
                m.validate(b, known=STAND_IN_SHA)
            self.assertEqual(getattr(c.exception, "code", None), "E228")


class TopBlock(unittest.TestCase):
    """Packet 2c: SD guard PATH and names snapshot, top level, before the boot-time start_fiio."""

    setUp = Guard.setUp
    stub = Guard.stub
    shells = Guard.shells
    each = Guard.each

    def test_text_once_before_call_and_equal_to_v257(self):
        from diskos_installer import imagebuild
        m = mod()
        out = m.patch(STAND_IN, known=STAND_IN_SHA).decode()
        self.assertEqual(out.count(m.TOP_BEGIN), 1)
        self.assertEqual(out.count(m.TOP_END), 1)
        i = out.index(m.TOP_END) + len(m.TOP_END) + 1
        self.assertTrue(out[i:].startswith("start_fiio\n"))
        self.assertEqual(out.count("\nstart_fiio\n"), 1)
        self.assertEqual(m._GUARD_PATH_LINE, imagebuild._GUARD_PATH_LINE)
        self.assertEqual(m._NAMES_PATH, imagebuild._NAMES_PATH)
        top = out[out.index(m.TOP_BEGIN):out.index(m.TOP_END)]
        self.assertIn(imagebuild._GUARD_PATH_LINE + "\n" + imagebuild._NAMES_PATH, top)
        self.assertNotIn("export PATH=/opt/diskos/bin", m.BLOCK)

    def test_validate_refusals(self):
        m = mod()
        out = m.patch(STAND_IN, known=STAND_IN_SHA).decode()
        top = out[out.index(m.TOP_BEGIN):out.index(m.TOP_END) + len(m.TOP_END) + 1]
        cases = {
            "missing": out.replace(top, "", 1),
            "after": out.replace(top, "", 1).replace("\nstart_fiio\n", "\nstart_fiio\n" + top, 1),
            "twice": out.replace(top, top + top, 1),
            "no guard line": out.replace(m._GUARD_PATH_LINE + "\n", "", 1),
        }
        for name, bad in cases.items():
            with self.subTest(name):
                with self.assertRaises(Exception) as c:
                    m.validate(bad.encode(), known=STAND_IN_SHA)
                self.assertEqual(getattr(c.exception, "code", None), "E228")

    def test_refuses_missing_and_duplicate_boot_call(self):
        m = mod()
        for bad in (STAND_IN.replace(b"\nstart_fiio\n", b"\n"), STAND_IN + b"start_fiio\n"):
            with self.assertRaises(Exception) as c:
                m.patch(bad, known=hashlib.sha256(bad).hexdigest())
            self.assertEqual(getattr(c.exception, "code", None), "E227")

    def run_top(self, shell, selected=True, names=True):
        m = mod()
        out = m.patch(STAND_IN, known=STAND_IN_SHA).decode()
        top = out[out.index(m.TOP_BEGIN):out.index(m.TOP_END)]
        for a, b in (("/opt/diskos/bin", "/opt/bin"), ("/opt/diskos/netbin", "/opt/netbin")):
            top = top.replace(a, self.d + b)
        self.stub("opt/bin/diskos-selected", "sel", "exit 0" if selected else "exit 1")
        self.stub("opt/bin/diskos-names", "names", "exit 0" if names else "exit 1")
        os.makedirs(self.d + "/opt/netbin")
        # stand-in launcher: reports what a launched UI inherits
        script = top + 'start_fiio() { sh -c \'echo "$PATH" > %s/path; echo "${DISKOS_NETWORK_NAMES-unset}" > %s/nn\'; }\n' \
            'start_fiio\n' % (self.d, self.d)
        script = 'DISKOS_NETWORK_NAMES=stale\nexport DISKOS_NETWORK_NAMES\n' + script
        r = subprocess.run([shell, "-c", script], env=dict(os.environ, PATH="/usr/bin:/bin"), timeout=20, capture_output=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        with open(self.d + "/path") as f:
            path = f.read().strip()
        with open(self.d + "/nn") as f:
            nn = f.read().strip()
        return path, nn

    def test_stock_selected_boot_still_has_guard_first(self):
        def f(sh):
            path, nn = self.run_top(sh, selected=False)
            self.assertTrue(path.startswith(self.d + "/opt/bin:"), path)
            self.assertNotIn("netbin", path)
            self.assertEqual(nn, "unset")
        self.each(f)

    def test_names_active_adds_netbin_and_flag(self):
        def f(sh):
            path, nn = self.run_top(sh, names=True)
            self.assertTrue(path.startswith(self.d + "/opt/netbin:" + self.d + "/opt/bin:"), path)
            self.assertEqual(nn, "v1")
        self.each(f)

    def test_names_inactive_neither(self):
        def f(sh):
            path, nn = self.run_top(sh, names=False)
            self.assertTrue(path.startswith(self.d + "/opt/bin:"), path)
            self.assertNotIn("netbin", path)
            self.assertEqual(nn, "unset")
        self.each(f)


class MainLoop(unittest.TestCase):
    """The REAL patched script (start_fiio, stop_fiio, main watchdog loop) with only paths, sleeps and the loop end
    rewritten; stub binaries log every start. Players and UIs follow plan files so crashes and uptimes are scripted."""

    setUp = Guard.setUp
    shells = Guard.shells
    each = Guard.each

    def stub(self, rel, tag, body):
        p = os.path.join(self.d, rel)
        with open(p, "w") as f:
            f.write("#!/bin/sh\necho %s $$ >> %s\necho RM $(command -v rm) >> %s\n%s\n" % (tag, self.log, self.log, body))
        os.chmod(p, 0o755)

    def plan_body(self, name):
        # run N: the Nth start follows line N of <name>.plan: "run" or "<sleep> <status> <uptime at exit>".
        d = self.d
        return ('n=$(cat %(d)s/%(n)s.cnt 2>/dev/null || echo 0); n=$((n + 1)); echo $n > %(d)s/%(n)s.cnt\n'
                'set -- $(sed -n "${n}p" %(d)s/%(n)s.plan 2>/dev/null)\n'
                '[ -z "$1" ] || [ "$1" = run ] && exec sleep 60\n'
                'sleep $1; [ "$3" ] && echo "$3.5 1" > %(d)s/uptime; [ "$4" ] && echo CRASH >> %(d)s/log; exit $2\n'
                % {"d": d, "n": name})

    def run_loop(self, shell, ui=(), retry=(), player=(), build=None, launcher="hang", state="/tmp/.diskos_",
                 hash_slow=False, state_dirs=(), want=1, app=False, selected=True, debug=False, both=False):
        d = self.d
        for name, lines in (("ui", ui), ("retry", retry), ("player", player)):
            with open("%s/%s.plan" % (d, name), "w") as f:
                f.write("".join(l + "\n" for l in lines))
        out = mod().patch(STAND_IN, known=STAND_IN_SHA).decode()
        for a, b in (("/opt/diskos/bin", "/opt/bin"), ("/opt/diskos", "/opt"), ("/usr/bin/mq_player", "/usrbin/mq_player"),
                     ("/usr/data", "/usr/data"), ("/tmp/.diskos_ready", "/tmp/ready"), ("/proc/uptime", "/uptime"),
                     ("/etc/diskos_manifest", "/etc/manifest"), ("-lt 15 ]", "-lt 5 ]"),
                     ("/sys/bus/platform/drivers/pwm-backlight/backlight/backlight/backlight/brightness", "/backlight"),
                     ("/run/fiio-apps/launch", "/appreq"), ("/tmp/.diskos_", "/tmp/.diskos_")):
            out = out.replace(a, d + b if a != "-lt 15 ]" else b)
        if state != "/tmp/.diskos_":
            out = out.replace(d + "/tmp/.diskos_", state)
        out = out.replace("sleep 2\n", "sleep 0.2\n").replace("sleep 1\n", "sleep 0.1\n")
        out = out.replace("usleep 100000", "sleep 0.05").replace("    wait_for_app_request 10\ndone", "    _tick\ndone")
        # Reap both stubs before the first poll for simultaneous deaths.
        poll = 'wait "$PID_UI"; wait "$PID_PLAYER"\n' if both else ""
        out = out.replace("wait_for_app_request 30\n", poll)
        if debug:
            out = out.replace('COREDUMP_FLAG="0"', 'COREDUMP_FLAG="1"')
        hdr = ('_tk=0\n_ex=0\nL=%(d)s/log\n'
               'killall() { echo killall >> $L; }\n'
               '%(h)ssleep() { [ "$1" = 0.05 ] || echo sleep $1 $PID_PLAYER >> $L; command sleep "$@"; }\n'
               'fin() { echo "PIDUI $PID_UI" >> $L; echo "PIDPL $PID_PLAYER" >> $L\n'
               '  kill -0 "$PID_PLAYER" 2>/dev/null && echo PLAYERALIVE >> $L\n'
               '  kill -0 "$PID_UI" 2>/dev/null && echo UIALIVE >> $L\n'
               '  kill "$PID_UI" "$PID_PLAYER" 2>/dev/null; echo DONE >> $L; }\n'
               '_tick() { _tk=$((_tk + 1)); [ "$_tk" -ge 200 ] && { fin; exit 0; }\n'
               '%(a)s'
               '  if [ "$(grep -cE "^(first|retry|stock|launch) " $L)" -ge %(w)d ]; then _ex=$((_ex + 1))\n'
               '    [ "$_ex" -ge 6 ] && { fin; exit 0; }; fi; sleep 0.05; }\n') % {"d": d, "w": want, "a": ('  [ ! -e %s/appdone ] && [ "$(grep -c "^stock " $L)" -ge 1 ] && : > %s/appreq && : > %s/appdone\n' % ((d,) * 3)) if app else "", "h": 'sha256sum() { echo hash $PID_PLAYER >> $L; command sha256sum "$@"; }\n' if hash_slow else ""}
        out = out.replace("\n", "\n" + hdr, 1)
        self.stub("usr/data/mq_player", "dplayer", self.plan_body("player"))
        self.stub("usrbin/mq_player", "splayer", "exec sleep 60")
        self.stub("bin/mq_player", "stockplayer", "exec sleep 60")
        self.stub("opt/bin/diskos-selected", "sel", "exit 0" if selected else "exit 1")
        self.stub("opt/bin/diskos-names", "names", "exit 1")
        self.stub("opt/bin/rm", "rmguard", "exec /bin/rm \"$@\"")
        self.stub("usr/data/mq_ui", "first", self.plan_body("ui"))
        self.stub("opt/mq_ui", "retry", self.plan_body("retry"))
        self.stub("bin/mq_ui", "stock", "exec sleep 60" if selected else self.plan_body("ui"))
        self.stub("opt/bin/diskos-launch", "launch", "exec sleep 60")
        open(d + "/tmp/ready", "w").close()
        with open(d + "/uptime", "w") as f:
            f.write("100.5 1\n")
        with open(d + "/opt/mq_ui", "rb") as fh:
            sha = hashlib.sha256(fh.read()).hexdigest()
        with open(d + "/etc/manifest", "w") as f:
            f.write("VERSION=1\nSHA256=%s\n" % sha)
        os.makedirs(d + "/usr/data/fiio/log", exist_ok=True)
        for sd in state_dirs:
            os.makedirs(d + sd)
        if build:
            with open(d + "/tmp/.diskos_run", "w") as f:
                f.write("VERSION=1\nBUILD=%s\n" % build)
        env = dict(os.environ, PATH=d + "/bin:" + os.environ["PATH"])
        subprocess.run([shell, "-c", out], env=env, timeout=40, capture_output=True)
        with open(self.log) as f:
            return [l.split() for l in f.read().split("\n") if l.strip()]

    def setUp(self):
        Guard.setUp(self)
        os.makedirs(self.d + "/usrbin")
        self.stub("opt/mq_ui", "retry", "exit 0")   # real bytes for the manifest hash; run_loop replaces the body

    @staticmethod
    def tags(r, names=("first", "retry", "stock", "launch")):
        return [l[0] for l in r if l[0] in names]

    def players(self, r):
        return [l for l in r if l[0] in ("dplayer", "splayer", "stockplayer")]

    def assert_ui_only(self, r):
        """The player never changed and no radio or player kill ran."""
        self.assertEqual(len(self.players(r)), 1, r)
        self.assertEqual([l for l in r if l[0] == "killall"], [], r)
        self.assertIn(["PLAYERALIVE"], r)
        pid = [l for l in r if l[0] == "dplayer"][0][1]
        self.assertIn(["PIDPL", pid], r)

    def test_diskos_ui_crash_restarts_only_the_ui(self):
        def f(sh):
            r = self.run_loop(sh, ui=("0.2 3 101",), want=2)
            self.assertEqual(self.tags(r), ["first", "retry"])
            self.assert_ui_only(r)
            self.assertIn(["UIALIVE"], r)
            retry_pid = [l for l in r if l[0] == "retry"][0][1]
            self.assertIn(["PIDUI", retry_pid], r)
            self.assertNotEqual(retry_pid, [l for l in r if l[0] == "first"][0][1])
            self.assertFalse(os.path.exists(self.d + "/backlight"))
        self.each(f)

    def test_stock_backlight_write(self):
        def f(sh):
            for options, tags in ((dict(selected=False), ["stock", "stock"]),
                                  (dict(player=("0.05 1 101",), both=True), ["first", "retry"]),
                                  (dict(debug=True), ["first"])):
                with self.subTest(options=options):
                    self.setUp()
                    r = self.run_loop(sh, ui=("0.1 3 101",), want=2, **options)
                    self.assertEqual(self.tags(r), tags)
                    self.assertIn(["killall"], r)
                    with open(self.d + "/backlight") as fh:
                        self.assertEqual(fh.read().strip(), "0")
        self.each(f)

    def test_player_death_preserves_one_ui_failure(self):
        def f(sh):
            r = self.run_loop(sh, ui=("0.1 3 101",), player=("0.4 1 102 crash",), want=3)
            self.assertEqual(self.tags(r), ["first", "retry", "retry"])
            self.assertEqual([p[0] for p in self.players(r)], ["dplayer", "splayer"])
            self.assertIn(["CRASH"], r)
            with open(self.d + "/tmp/.diskos_ui_fail") as fh:
                self.assertEqual(fh.read().strip(), "1")
        self.each(f)

    def test_hung_ota_launcher_is_killed_and_only_the_ui_restarts(self):
        def f(sh):
            r = self.run_loop(sh, build="trial", want=2)
            self.assertEqual(self.tags(r), ["launch", "retry"])
            self.assert_ui_only(r)
            self.assertIn(["UIALIVE"], r)
            self.assertFalse(os.path.exists(self.d + "/tmp/.diskos_launch_token"))
        self.each(f)

    def test_abnormal_long_runs_latch_stock_after_two(self):
        def f(sh):
            r = self.run_loop(sh, ui=("0.2 3 140",), retry=("0.2 3 190",), want=3)
            self.assertEqual(self.tags(r), ["first", "retry", "stock"])
            self.assert_ui_only(r)
            with open(self.d + "/tmp/.diskos_ui_fail") as fh:
                self.assertEqual(fh.read().strip(), "2")
        self.each(f)

    def test_status_zero_and_long_resets_but_short_or_abnormal_counts(self):
        def f(sh):
            r = self.run_loop(sh, ui=("0.2 3 140",), retry=("0.2 0 200", "0.2 3 260", "0.2 0 300"), want=5)
            self.assertEqual(self.tags(r), ["first", "retry", "retry", "retry", "retry"])
            self.assert_ui_only(r)
            self.setUp()
            r = self.run_loop(sh, ui=("0.2 0 101",), retry=("0.2 0 102",), want=3)
            self.assertEqual(self.tags(r), ["first", "retry", "stock"])
        self.each(f)

    def test_unwritable_state_is_stock_and_script_keeps_running(self):
        def f(sh):
            r = self.run_loop(sh, state="/nonexistent/.diskos_")
            self.assertEqual(self.tags(r), ["stock"])
            self.assertIn(["DONE"], r)
            self.assertIn(["UIALIVE"], r)
            self.setUp()   # fail record unwritable on a restart: stock UI alone, player untouched
            r = self.run_loop(sh, ui=("0.2 3 101",), state_dirs=("/tmp/.diskos_ui_fail",), want=2)
            self.assertEqual(self.tags(r), ["first", "stock"])
            self.assert_ui_only(r)
            self.assertIn(["DONE"], r)
            self.setUp()   # launch token cannot be created: no OTA launcher, stock UI
            r = self.run_loop(sh, build="trial", state_dirs=("/tmp/.diskos_launch_token",))
            self.assertEqual(self.tags(r), ["stock"])
            self.assertIn(["DONE"], r)
        self.each(f)

    def test_sd_guard_rm_is_effective_inside_every_launched_process(self):
        def f(sh):
            seen = set()
            for kw in ({"build": "trial", "want": 2},
                       {"ui": ("0.2 3 101",), "retry": ("0.2 3 102",), "want": 4, "app": True}):
                self.setUp()
                guard = self.d + "/opt/bin/rm"
                r = self.run_loop(sh, **kw)
                for tag in ("first", "launch", "retry", "stock", "dplayer", "splayer", "stockplayer"):
                    seen.update(l[0] for l in r if l[0] == tag)
                rms = [l for l in r if l[0] == "RM"]
                self.assertTrue(rms)
                for l in rms:
                    self.assertEqual(l, ["RM", guard], l)
                starts = [l for l in r if l[0] in ("first", "launch", "retry", "stock", "dplayer", "splayer", "stockplayer")]
                self.assertEqual(len(rms), len(starts) + len([l for l in r if l[0] in ("sel", "names", "rmguard")]), r)
            self.assertEqual(seen, {"first", "launch", "retry", "stock", "dplayer", "stockplayer", "splayer"} - {"splayer"})
        self.each(f)

    def test_fresh_boot_starts_first_and_writes_state(self):
        def f(sh):
            self.assertEqual(os.listdir(self.d + "/tmp"), [])
            r = self.run_loop(sh)
            self.assertEqual(self.tags(r), ["first"])
            with open(self.d + "/tmp/.diskos_ui_t0") as fh:
                self.assertEqual(fh.read().strip(), "100")
            self.assertFalse(os.path.exists(self.d + "/tmp/.diskos_ui_fail"))
        self.each(f)

    def test_player_death_keeps_stock_restart_with_fast_player_first(self):
        def f(sh):
            r = self.run_loop(sh, player=("0.4 1 0 crash",), hash_slow=True, want=2)
            self.assertEqual(self.tags(r), ["first", "retry"])
            self.assertEqual(len([l for l in r if l[0] == "killall"]), 1)   # stock stop_fiio ran
            self.assertEqual(len([l for l in r if l[0] == "hash"]), 1)
            self.assertFalse(os.path.exists(self.d + "/tmp/.diskos_ui_fail"))
            old = [l for l in r if l[0] == "dplayer"][0][1]
            after = r[r.index(["CRASH"]):]
            # Logging by a background stub is asynchronous, so order is judged by $PID_PLAYER at each sleep/hash:
            # it must already be the new player (not the dead one) before any hash or sleep runs.
            waits = [l for l in after if l[0] in ("sleep", "hash")]
            self.assertTrue(waits)
            for l in waits:
                self.assertNotEqual(l[-1], old, l)
            self.assertEqual(len([l for l in r if l[0] == "splayer"]), 1)
        self.each(f)


class RealScript(unittest.TestCase):
    @unittest.skipUnless(os.environ.get("DISKOS_FW273_INIT"), "set DISKOS_FW273_INIT to the V2.73 fiio_init.sh")
    def test_real(self):
        m = mod()
        with open(os.environ["DISKOS_FW273_INIT"], "rb") as f:
            raw = f.read()
        self.assertEqual(hashlib.sha256(raw).hexdigest(), m.KNOWN_FIIO_INIT_273_SHA256)
        out = m.patch(raw)
        m.validate(out)
        self.assertEqual(out.count(m.ANCHOR.encode()), 1)
        self.assertEqual(raw.count(m.TOP_ANCHOR.encode()), 1)
        self.assertEqual(out.count(m.TOP_INSERT.encode()), 1)
        print("real: %d -> %d bytes, +%d lines" % (len(raw), len(out), out.count(b"\n") - raw.count(b"\n")))
        r = subprocess.run(["/bin/sh", "-n"], input=out, capture_output=True)
        self.assertEqual(r.returncode, 0, r.stderr)


if __name__ == "__main__":
    unittest.main()
