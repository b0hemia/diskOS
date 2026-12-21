# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
"""Boot hook for stock firmware V2.73's fiio_init.sh (packets 1-2a: pin, anchor, in-place launch, crash guard, validator).

V2.73 watches the UI by PID (kill -0 "$PID_UI", polled about every second) and, when that PID dies, kills mq_player and
the radios and restarts the stock names. So diskOS must BE the process fiio_init started: the hook below launches
/usr/data/mq_ui as the very same backgrounded simple command stock uses (the shell forks, the child execs; $! is that
PID). It never forks-and-exits and never waits for it; the only process control is the packet 2b supervisor's one kill.

The patch is one insertion at the top of start_fiio(); every stock byte stays where it was, so removing the marked block
must give back the pinned stock script exactly (validate() checks that). When the diskOS gate does not hold the
function falls through to stock. start_fiio is also called from the third-party apps return path with reason
"third_party_return"; that reason is excluded, so the apps branch (/run/fiio-apps, mq_player --app) is untouched.

Packet 2b: when S97 selected a signed non-flashed build (/tmp/.diskos_run BUILD=trial|good|prev) the first start runs
/opt/diskos/bin/diskos-launch as the watched PID, with a bounded background supervisor (15 s) that revokes the launch
token and stops only that PID when the launcher never reports a running build.
Packet 2c: a second, top-level insertion right before the boot-time column-0 "start_fiio" call exports the SD guard PATH
and takes the boot names snapshot (same shell as the V2.57 hook), so a stock-selected boot and every respawn inherit them.
TODO(packet 3): launcher argv[0] review: launcher PID semantics (diskos_launch.c argv[0], deploy recipe),
decision on /run/fiio-apps (Q1).
"""
import hashlib

from .errors import BuildError

# sha256 of the exact V2.73 /usr/project/fiio_init.sh (214 lines). Any other script is refused; no override.
KNOWN_FIIO_INIT_273_SHA256 = "1bb422dce84551ca449e7e76a3993eb45e2e745b48b1be49d99605284d04adbb"

# V2.73 lines 55-56. Must occur exactly once; the block goes right after it.
ANCHOR = 'start_fiio() {\n    local startup_reason=${1:-boot}\n'

# The boot-time call: the one column-0 line (V2.73 line 184). Other calls are indented, inside functions or the loop.
TOP_ANCHOR = "\nstart_fiio\n"
TOP_BEGIN = "# --- diskOS boot hook V2.73 top (packet 2c) ---"
TOP_END = "# --- end diskOS boot hook V2.73 top ---"
# Same shell as imagebuild._GUARD_PATH_LINE and _NAMES_PATH (imagebuild imports this module, so they are copied; a test
# keeps them equal).
_GUARD_PATH_LINE = "export PATH=/opt/diskos/bin:$PATH"
_NAMES_PATH = (
    'unset DISKOS_NETWORK_NAMES\n'
    '# Boot snapshot only; descendants and both watchdog branches inherit this.\n'
    'if /opt/diskos/bin/diskos-selected && /opt/diskos/bin/diskos-names --active; then\n'
    '    export DISKOS_NETWORK_NAMES=v1\n'
    '    export PATH=/opt/diskos/netbin:$PATH\n'
    'fi\n'
)
TOP_BLOCK = (
    TOP_BEGIN + "\n"
    "_dk_ui_exited=0\n"
    "# diskOS SD guard: /opt/diskos/bin/rm refuses card operands. Exported before the first start_fiio so the\n"
    "# initial launch, every respawn and the stock fallback inherit it.\n"
    + _GUARD_PATH_LINE + "\n" + _NAMES_PATH + TOP_END + "\n"
)
TOP_INSERT = "\n" + TOP_BLOCK + "start_fiio\n"

BEGIN = "    # --- diskOS boot hook V2.73 (packet 1) ---"
END = "    # --- end diskOS boot hook V2.73 ---"
_GATE = ('/opt/diskos/bin/diskos-selected && [ -f /tmp/.diskos_ready ] && [ -f /usr/data/mq_ui ]'
         ' && [ -f /usr/data/mq_player ]')

_NORMAL_RUN_SECS = 30   # same as the V2.57 hook: a run shorter than this is a failure
_HASH_BOUND_SECS = 10   # the read-only copy's hash check must finish by then, else stock
_MAX_FAILS = 2
_STARTUP_BOUND_SECS = 15   # same as the V2.57 hook: the OTA launcher must report a running build by then

_GUARD_LINES = (
    "/tmp/.diskos_ui_t0",
    "/tmp/.diskos_ui_fail",
    "[ -L /tmp/.diskos_ui_t0 ] || [ -L /tmp/.diskos_ui_fail ]",
    '[ "${_dk_st:-0}" != 0 ] || [ "$((_dk_n - _dk_t0))" -lt %d ]' % _NORMAL_RUN_SECS,
    "/usr/bin/mq_player &",
    "[ \"$_dk_go\" = 1 ] || _dk_latch=1",
    "printf '%s\\n' \"$_dk_f\" > /tmp/.diskos_ui_fail || _dk_go=0",
    "printf '%s\\n' \"${_dk_n%.*}\" > /tmp/.diskos_ui_t0 || _dk_go=0",
    '[ "$_dk_f" -ge %d ]' % _MAX_FAILS,
    '[ "$_dk_w" -lt %d ]' % _HASH_BOUND_SECS,
    "sha256sum /opt/diskos/mq_ui",
    "grep '^SHA256=' /etc/diskos_manifest",
    'PATH=/opt/diskos:$PATH FIIO_UI_STARTUP_REASON="$startup_reason" mq_ui &',
    'FIIO_UI_STARTUP_REASON="$startup_reason" /usr/data/mq_ui &',
)

# The supervisor's own process-control forms: the only ones the block may contain. Each must occur exactly once.
_SUPERVISOR_FORMS = (
    'kill -9 "$_dk_lp" 2>/dev/null',
    '$(readlink /proc/"$_dk_lp"/exe 2>/dev/null)',
)

# Every line of the OTA branch; a patched script missing any of them is refused.
_OTA_LINES = (
    "[ -f /tmp/.diskos_run ] && [ ! -L /tmp/.diskos_run ] && [ -x /opt/diskos/bin/diskos-launch ]",
    "case \"$_dk_b\" in trial|good|prev) _dk_ota=1;; esac",
    "if ( : > /tmp/.diskos_launch_token ); then",
    'FIIO_UI_STARTUP_REASON="$startup_reason" /opt/diskos/bin/diskos-launch /usr/data/mq_ui &',
    "_dk_lp=$PID_UI",
    '[ ! -f /tmp/.diskos_launched ] && [ -d /proc/"$_dk_lp" ]',
    '[ "$_dk_e" != /usr/bin/mq_ui ]',
    "rm -f /tmp/.diskos_launch_token",
    'kill -9 "$_dk_lp" 2>/dev/null',
)

BLOCK = (
    BEGIN + "\n"
    "    # Same gate as the V2.57 hook (S96 selection, S97 readiness, both binaries present). The apps return is\n"
    "    # excluded so the stock third-party apps path keeps its stock behaviour. _dk_only=1 (set by the main-loop\n"
    "    # insertion below) is a UI-only restart: the player is alive and is never touched.\n"
    "    # Crash guard (state in /tmp only, gone at reboot): an abnormal exit or a run under @NORMAL@ s counts as a\n"
    "    # failure; a reset needs exit 0 AND a run of @NORMAL@ s or more. The first start uses /usr/data/mq_ui; a restart\n"
    "    # uses only the hash-verified read-only /opt/diskos/mq_ui, and only while fewer than @MAX@ failures are\n"
    "    # recorded. Otherwise (or when any state write fails) this boot stays on the stock UI (_dk_latch).\n"
    "    _dk_own=0\n"
    "    if [ \"$_dk_only\" = 1 ] || { " + _GATE + ' && [ "$startup_reason" != third_party_return ]; }; then\n'
    "        _dk_go=1\n"
    "        _dk_ui=first\n"
    "        _dk_f=0\n"
    "        [ \"$_dk_latch\" = 1 ] && _dk_go=0\n"
    "        if [ -L /tmp/.diskos_ui_t0 ] || [ -L /tmp/.diskos_ui_fail ]; then\n"
    "            _dk_go=0\n"
    "        elif [ -f /tmp/.diskos_ui_t0 ]; then\n"
    "            _dk_ui=retry\n"
    "            _dk_t0=\n"
    "            read _dk_t0 < /tmp/.diskos_ui_t0\n"
    "            [ -f /tmp/.diskos_ui_fail ] && read _dk_f < /tmp/.diskos_ui_fail\n"
    "            _dk_n=\n"
    "            read _dk_n _dk_x < /proc/uptime\n"
    "            _dk_n=${_dk_n%.*}\n"
    "            case \"$_dk_t0\" in ''|*[!0-9]*) _dk_go=0;; esac\n"
    "            case \"$_dk_f\" in ''|*[!0-9]*) _dk_go=0;; esac\n"
    "            case \"$_dk_n\" in ''|*[!0-9]*) _dk_go=0;; esac\n"
    "            if [ \"$_dk_go\" = 1 ]; then\n"
    "                if [ \"$_dk_f\" -ge @MAX@ ]; then\n"
    "                    _dk_go=0\n"
    "                elif [ \"$_dk_ui_exited\" != 1 ]; then\n"
    "                    :  # Stock stopped the UI. Preserve the count.\n"
    "                elif [ \"${_dk_st:-0}\" != 0 ] || [ \"$((_dk_n - _dk_t0))\" -lt @NORMAL@ ]; then\n"
    "                    _dk_f=$((_dk_f + 1))\n"
    "                else\n"
    "                    _dk_f=0\n"
    "                fi\n"
    "                [ \"$_dk_f\" -ge @MAX@ ] && _dk_go=0\n"
    "            fi\n"
    "        elif [ \"$_dk_only\" = 1 ]; then\n"
    "            _dk_go=0\n"
    "        fi\n"
    "        # A restart (or a UI-only restart) delays nothing before the player is back: a running player stays; a\n"
    "        # dead one is started now with the fast /usr/bin/mq_player (the /usr/data wrapper can take 20 s, longer\n"
    "        # than the armed watchdog). The hash check below then only delays the UI.\n"
    "        _dk_rt=0\n"
    "        if [ \"$_dk_ui\" = retry ] || [ \"$_dk_only\" = 1 ]; then\n"
    "            _dk_rt=1\n"
    "            if [ \"$_dk_only\" != 1 ]; then\n"
    "                /usr/bin/mq_player &\n"
    "                PID_PLAYER=$!\n"
    "            fi\n"
    "        fi\n"
    "        if [ \"$_dk_go\" = 1 ] && [ \"$_dk_ui\" = retry ]; then\n"
    "            rm -f /tmp/.diskos_ui_chk /tmp/.diskos_ui_chk.tmp\n"
    "            (\n"
    "                grep '^SHA256=' /etc/diskos_manifest 2>/dev/null | {\n"
    "                    IFS== read _dk_k _dk_m\n"
    "                    sha256sum /opt/diskos/mq_ui 2>/dev/null | {\n"
    "                        read _dk_h _dk_r\n"
    "                        if [ -n \"$_dk_m\" ] && [ \"$_dk_h\" = \"$_dk_m\" ]; then echo ok; else echo no; fi > /tmp/.diskos_ui_chk.tmp\n"
    "                    }\n"
    "                }\n"
    "                mv -f /tmp/.diskos_ui_chk.tmp /tmp/.diskos_ui_chk\n"
    "            ) &\n"
    "            _dk_w=0\n"
    "            while [ \"$_dk_w\" -lt @HASH@ ] && [ ! -f /tmp/.diskos_ui_chk ]; do\n"
    "                sleep 1\n"
    "                _dk_w=$((_dk_w + 1))\n"
    "            done\n"
    "            _dk_r=no\n"
    "            [ -f /tmp/.diskos_ui_chk ] && read _dk_r < /tmp/.diskos_ui_chk\n"
    "            rm -f /tmp/.diskos_ui_chk /tmp/.diskos_ui_chk.tmp\n"
    "            [ \"$_dk_r\" = ok ] || _dk_go=0\n"
    "        fi\n"
    "        # Every state write is checked; a failed one leaves this boot on the stock UI.\n"
    "        if [ \"$_dk_ui\" = retry ] && [ \"$_dk_ui_exited\" = 1 ]; then\n"
    "            [ \"$_dk_go\" = 1 ] || _dk_f=@MAX@\n"
    "            printf '%s\\n' \"$_dk_f\" > /tmp/.diskos_ui_fail || _dk_go=0\n"
    "        fi\n"
    "        if [ \"$_dk_go\" = 1 ]; then\n"
    "            _dk_n=\n"
    "            read _dk_n _dk_x < /proc/uptime\n"
    "            printf '%s\\n' \"${_dk_n%.*}\" > /tmp/.diskos_ui_t0 || _dk_go=0\n"
    "        fi\n"
    "        if [ \"$_dk_go\" = 1 ]; then\n"
    "            if [ \"$_dk_ui\" = retry ]; then\n"
    '                PATH=/opt/diskos:$PATH FIIO_UI_STARTUP_REASON="$startup_reason" mq_ui &\n'
    "                PID_UI=$!\n"
    "                _dk_own=1\n"
    "            else\n"
    "                # First start. When S97 selected a signed non-flashed build, the OTA launcher is the watched PID\n"
    "                # (it replaces itself with the UI in place); otherwise the flashed UI runs as before.\n"
    "                _dk_ota=0\n"
    "                if [ -f /tmp/.diskos_run ] && [ ! -L /tmp/.diskos_run ] && [ -x /opt/diskos/bin/diskos-launch ]; then\n"
    "                    _dk_b=\n"
    "                    _dk_k=\n"
    "                    while IFS== read _dk_k _dk_v || [ -n \"$_dk_k\" ]; do\n"
    "                        if [ \"$_dk_k\" = BUILD ]; then _dk_b=$_dk_v; break; fi\n"
    "                        _dk_k=\n"
    "                    done < /tmp/.diskos_run\n"
    "                    case \"$_dk_b\" in trial|good|prev) _dk_ota=1;; esac\n"
    "                fi\n"
    "                if [ \"$_dk_ota\" = 1 ]; then\n"
    "                    rm -f /tmp/.diskos_launch_token\n"
    "                    if ( : > /tmp/.diskos_launch_token ); then\n"
    '                        FIIO_UI_STARTUP_REASON="$startup_reason" /opt/diskos/bin/diskos-launch /usr/data/mq_ui &\n'
    "                        PID_UI=$!\n"
    "                        _dk_own=1\n"
    "                        _dk_lp=$PID_UI\n"
    "                        # Bounded supervisor: never blocks start_fiio. If the launcher has not reported a running\n"
    "                        # build in time and is not the stock UI, revoke the token and stop that one PID only; the\n"
    "                        # main-loop insertion then restarts only the UI through the crash guard above.\n"
    "                        (\n"
    "                            _dk_w=0\n"
    "                            while [ \"$_dk_w\" -lt @BOUND@ ] && [ ! -f /tmp/.diskos_launched ] && [ -d /proc/\"$_dk_lp\" ]; do\n"
    "                                sleep 1\n"
    "                                _dk_w=$((_dk_w + 1))\n"
    "                            done\n"
    "                            if [ ! -f /tmp/.diskos_launched ] && [ -d /proc/\"$_dk_lp\" ]; then\n"
    "                                _dk_e=$(readlink /proc/\"$_dk_lp\"/exe 2>/dev/null)\n"
    "                                if [ \"$_dk_e\" != /usr/bin/mq_ui ]; then\n"
    "                                    rm -f /tmp/.diskos_launch_token\n"
    "                                    kill -9 \"$_dk_lp\" 2>/dev/null\n"
    "                                fi\n"
    "                            fi\n"
    "                        ) &\n"
    "                    else\n"
    "                        _dk_go=0\n"
    "                    fi\n"
    "                else\n"
    '                    FIIO_UI_STARTUP_REASON="$startup_reason" /usr/data/mq_ui &\n'
    "                    PID_UI=$!\n"
    "                    _dk_own=1\n"
    "                fi\n"
    "            fi\n"
    "        fi\n"
    "        [ \"$_dk_go\" = 1 ] || _dk_latch=1\n"
    "        if [ \"$_dk_rt\" = 1 ]; then\n"
    "            # Restart: the player is already running; a refused diskOS gets the stock UI alone.\n"
    "            if [ \"$_dk_go\" != 1 ]; then\n"
    '                FIIO_UI_STARTUP_REASON="$startup_reason" mq_ui &\n'
    "                PID_UI=$!\n"
    "            fi\n"
    "            return 0\n"
    "        fi\n"
    "        if [ \"$_dk_go\" = 1 ]; then\n"
    "            sleep 2\n"
    "            /usr/data/mq_player &\n"
    "            PID_PLAYER=$!\n"
    "            return 0\n"
    "        fi\n"
    "    fi\n"
    # Stock's debug (coredump) branch also launches /usr/data/mq_ui. Without readiness that would start diskOS with the
    # gate bypassed, so there it takes the stock bare names, as the V2.57 hook did. A spent crash guard lands here too.
    '    if [ "$COREDUMP_FLAG" = "1" ]; then\n'
    "        local COREDUMP_FLAG=0 PLAYER_BINARY=mq_player\n"
    "    fi\n"
    + END + "\n"
).replace("@NORMAL@", str(_NORMAL_RUN_SECS)).replace("@MAX@", str(_MAX_FAILS)).replace(
    "@HASH@", str(_HASH_BOUND_SECS)).replace("@BOUND@", str(_STARTUP_BOUND_SECS))

# V2.73 line 200. Keep the stock write unless the live player can stay up.
LIGHT_ANCHOR = "        echo 0 > /sys/bus/platform/drivers/pwm-backlight/backlight/backlight/backlight/brightness\n"
LIGHT_BEGIN = "        # --- diskOS boot hook V2.73 backlight ---"
LIGHT_END = "        # --- end diskOS boot hook V2.73 backlight ---"
LIGHT_INSERT = (
    LIGHT_BEGIN + "\n"
    "        _dk_light_pending=1\n"
    '        if [ "$_dk_own" != 1 ] || [ "$COREDUMP_FLAG" = 1 ] || ! kill -0 "$PID_PLAYER" 2>/dev/null; then\n'
    "            _dk_light_pending=0\n"
    + LIGHT_ANCHOR + "        fi\n" + LIGHT_END + "\n"
)

# Main loop, right before stock's "stop_fiio crash" (the one 8-space line). When diskOS owns the UI and the UI died while
# the player lives, only the UI is restarted (guard, verified copy or stock UI) and the loop continues: stop_fiio, and
# with it the player and radio kills, is never reached. A dead player (or both dead, or a stock UI) keeps stock behaviour.
# wait reaps the dead UI so its exit status feeds the crash guard. The debug (coredump) boot keeps stock's exit.
LOOP_ANCHOR = "        stop_fiio crash\n"
LOOP_BEGIN = "        # --- diskOS boot hook V2.73 loop ---"
LOOP_END = "        # --- end diskOS boot hook V2.73 loop ---"
LOOP_BLOCK = (
    LOOP_BEGIN + "\n"
    "        _dk_ui_exited=0\n"
    "        _dk_st=0\n"
    '        if [ "$failed_process" = mq_ui ] && [ "$_dk_own" = 1 ] && [ "$COREDUMP_FLAG" != 1 ]; then\n'
    '            wait "$PID_UI" 2>/dev/null\n'
    "            _dk_st=$?\n"
    '            if kill -0 "$PID_PLAYER" 2>/dev/null; then\n'
    "                _dk_ui_exited=1\n"
    "                _dk_only=1\n"
    "                start_fiio\n"
    "                _dk_only=0\n"
    "                continue\n"
    "            fi\n"
    '            if [ "$_dk_light_pending" = 1 ]; then\n'
    + LIGHT_ANCHOR + "            fi\n"
    "        fi\n"
    + LOOP_END + "\n"
)
_LOOP_FORMS = ('kill -0 "$PID_PLAYER" 2>/dev/null', 'wait "$PID_UI" 2>/dev/null')



def _refuse(msg):
    raise BuildError("V2.73 boot hook: " + msg, code="E227",
                     action="this firmware's fiio_init.sh is not the reviewed V2.73 script; do NOT flash")


def _bad(msg):
    raise BuildError("V2.73 boot hook validation: " + msg, code="E228", action="do NOT flash")


def patch(script, known=None):
    """Return the V2.73 fiio_init.sh with the hook inserted. Refuses (E227) on any hash or anchor mismatch."""
    script = bytes(script)
    known = known or KNOWN_FIIO_INIT_273_SHA256
    if hashlib.sha256(script).hexdigest() != known:
        _refuse("script hash is not the pinned V2.73 one")
    if script.count(ANCHOR.encode()) != 1:
        _refuse("start_fiio anchor must occur exactly once (found %d)" % script.count(ANCHOR.encode()))
    if script.count(TOP_ANCHOR.encode()) != 1:
        _refuse("boot-time start_fiio line must occur exactly once (found %d)" % script.count(TOP_ANCHOR.encode()))
    if script.count(LOOP_ANCHOR.encode()) != 1:
        _refuse("main-loop stop_fiio crash line must occur exactly once (found %d)" % script.count(LOOP_ANCHOR.encode()))
    if script.count(LIGHT_ANCHOR.encode()) != 1:
        _refuse("backlight write must occur exactly once")
    out = script.replace(ANCHOR.encode(), (ANCHOR + BLOCK).encode(), 1)
    out = out.replace(TOP_ANCHOR.encode(), TOP_INSERT.encode(), 1)
    out = out.replace(LOOP_ANCHOR.encode(), (LOOP_BLOCK + LOOP_ANCHOR).encode(), 1)
    out = out.replace(LIGHT_ANCHOR.encode(), LIGHT_INSERT.encode(), 1)
    validate(out, known=known)
    return out


def validate(patched, known=None):
    """Prove a patched script (E228 otherwise): exactly the known stock bytes plus the canonical insertions."""
    known = known or KNOWN_FIIO_INIT_273_SHA256
    patched = bytes(patched)
    if b"\r" in patched:
        _bad("carriage return in script")
    want = (ANCHOR + BLOCK).encode()
    if patched.count(want) != 1 or patched.count(BEGIN.encode()) != 1 or patched.count(END.encode()) != 1:
        _bad("hook block missing, altered or applied more than once")
    # The top block sits immediately before the one column-0 start_fiio call, exactly once.
    if patched.count(TOP_INSERT.encode()) != 1 or patched.count(TOP_BEGIN.encode()) != 1 \
            or patched.count(TOP_END.encode()) != 1:
        _bad("top-level SD guard / names block missing, misplaced (must precede the boot start_fiio) or repeated")
    loop = (LOOP_BLOCK + LOOP_ANCHOR).encode()
    if patched.count(loop) != 1 or patched.count(LOOP_BEGIN.encode()) != 1 or patched.count(LOOP_END.encode()) != 1:
        _bad("main-loop UI-only recovery missing, misplaced (must precede stop_fiio crash) or repeated")
    if patched.count(LIGHT_INSERT.encode()) != 1 or patched.count(LIGHT_BEGIN.encode()) != 1 \
            or patched.count(LIGHT_END.encode()) != 1:
        _bad("backlight guard missing, altered or repeated")
    stock = patched.replace(want, ANCHOR.encode(), 1).replace(TOP_INSERT.encode(), TOP_ANCHOR.encode(), 1) \
        .replace(loop, LOOP_ANCHOR.encode(), 1).replace(LIGHT_INSERT.encode(), LIGHT_ANCHOR.encode(), 1)
    if hashlib.sha256(stock).hexdigest() != known:
        _bad("stock lines outside the hook changed")
    # Belt and braces on the block itself (it equals BLOCK, so these guard against edits to this module).
    rest = BLOCK
    for form in _SUPERVISOR_FORMS:
        if rest.count(form) != 1:
            _bad("supervisor form missing or repeated: %r" % form)
        rest = rest.replace(form, "")
    for word in ("kill", "wait", "exec", "fiio-apps", "--app", "run_third_party_app", "$("):
        if word in rest.replace("$((", ""):
            _bad("hook contains forbidden construct %r" % word)
    lp = LOOP_BLOCK
    for form in _LOOP_FORMS:
        if lp.count(form) != 1:
            _bad("main-loop form missing or repeated: %r" % form)
        lp = lp.replace(form, "")
    for word in ("kill", "wait", "killall", "stop_fiio", "exec", "$("):
        if word in lp.replace("$((", ""):
            _bad("main-loop insertion contains forbidden construct %r" % word)
    for line in _GUARD_LINES + _OTA_LINES:
        if line not in patched.decode():
            _bad("crash guard line missing: %r" % line)
    # Background jobs: hash helper, restart UI, first UI, player. Nothing else.
    if 'third_party_return' not in BLOCK or sum(1 for l in BLOCK.split("\n") if l.endswith(" &")) != 8:
        _bad("hook must exclude the apps return and background exactly hash check, UIs, launcher, supervisor and players")
