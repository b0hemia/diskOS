#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
# diskos-deploy.sh - verify a locally built mq_ui and hot-reload on compatible boots.
#
# This is for iterating on UI changes. A hand-deployed binary reverts to the flashed build on the
# next reboot (that is intentional). To bake a build in permanently, flash it with the installer.
#
# Usage:
#   DISKOS_IP=<device-ip> DISKOS_PW=<debug-mode-password> ./diskos-deploy.sh [path/to/mq_ui]
#
# Get the IP and a one-time SSH password from Debug Mode on the device (Settings > System). The
# password is regenerated on every enable and does not survive a reboot.
#
# Requires: sshpass, ssh, md5sum. Default binary path: ./mq_ui
set -eu

IP="${DISKOS_IP:?set DISKOS_IP to the device IP (shown in Debug Mode)}"
export SSHPASS="${DISKOS_PW:?set DISKOS_PW to the Debug Mode SSH password}"
BIN="${1:-mq_ui}"
[ -f "$BIN" ] || { echo "binary not found: $BIN" >&2; exit 1; }

# password via SSHPASS (sshpass -e), not the command line, so it is not visible in the process list
SSH=(sshpass -e ssh -o StrictHostKeyChecking=accept-new -o ConnectTimeout=8)
MD5=$(md5sum < "$BIN")
MD5=${MD5%% *}

remote=$(cat <<'REMOTE'
legacy_boot() {
    hook=/usr/project/fiio_init.sh
    [ -f "$hook" ] && [ ! -L "$hook" ] || return 1
    sum=$(sha256sum 2>/dev/null < "$hook") || return 1
    case "${sum%% *}" in
        ad8455ad0a3d9577260419a06ad2e0802c24bc6bb8e9ed4b64637b7bd968ccf2|866f214496fecf63ebd4a787040e82297c554c2a35db5853190ba5e86ad3fbe9)
            return 0 ;;
        c6471951b4139594e11bde1b5dff60f853db3b19ddd0283262b73e6e9cf2e177)
            ;;
        *) return 1 ;;
    esac

    selection=/tmp/.diskos_boot_select
    decided=$selection.decided
    [ -d "$decided" ] && [ ! -L "$decided" ] || return 1
    [ -f "$selection" ] && [ ! -L "$selection" ] || return 1
    [ "$decided" -nt "$selection" ]
    [ "$?" -eq 1 ] || return 1
    printf 'stock\n' | cmp -s "$selection" - || return 1

    player=$(pidof mq_player 2>/dev/null) || return 1
    case "$player" in ''|*[!0-9]*) return 1 ;; esac
    exe=$(readlink "/proc/$player/exe" 2>/dev/null) || return 1
    [ "$exe" = /usr/bin/mq_player ] || return 1

    # Preserve environment entry boundaries even if a value contains a newline.
    env_lines=$(tr '\n\000' '\001\n' 2>/dev/null < "/proc/$player/environ") || return 1
    printf '%s\n' "$env_lines" | grep -Fxq 'DISKOS_STOCK_WATCHDOG=1'
}

stage=
if legacy_boot; then
    stage=/usr/data/mq_ui.new
    cat > "$stage" && chmod 755 "$stage" || exit 1
    sum=$(md5sum < "$stage") || exit 1
else
    # S97 replaces unsigned developer builds at boot. Verify the stream
    # here without writing anything for the next boot or touching any UI.
    sum=$(md5sum) || exit 1
fi
actual=${sum%% *}
[ "$actual" = "$expected" ] || {
    echo "md5 mismatch (device=$actual) - aborting, live binary untouched" >&2
    exit 1
}
if [ -z "$stage" ]; then
    echo "Upload verified and discarded. To run this build, flash it with the diskOS installer using --ui PATH_TO_MQ_UI, then boot diskOS." >&2
    exit 1
fi

# Replace only the UI. Confirm the detached replacement before pruning any
# stock UI started by the watchdog. Leave the player alone.
mv -f "$stage" /usr/data/mq_ui || { echo "ERROR: could not swap in the new binary" >&2; exit 1; }
killall -9 mq_ui 2>/dev/null
setsid /usr/data/mq_ui </dev/null >/usr/data/diskos_boot.log 2>&1 &
# poll up to ~10s. Sleep FIRST, then check, so a check is always the last action before we decide
# (no trailing sleep that could miss a process which came up in the final second).
ok=0
i=0
while [ "$i" -lt 10 ]; do
  sleep 1
  for p in $(pidof mq_ui 2>/dev/null); do
    if [ "$(readlink /proc/$p/exe 2>/dev/null)" = /usr/data/mq_ui ]; then ok=1; fi
  done
  if [ "$ok" = 1 ]; then break; fi
  i=$((i + 1))
done
if [ "$ok" != 1 ]; then
  echo "ERROR: /usr/data/mq_ui did not come up - NOT pruning; the watchdog will restore stock" >&2
  exit 1
fi
# our build is confirmed running -> prune ONLY a genuine stock instance (exe is EXACTLY /usr/bin/mq_ui)
# that the watchdog may have raced in. Never kill a PID we cannot classify: an empty readlink means the
# PID vanished (or was reused), so leaving it alone avoids killing an unrelated process.
for p in $(pidof mq_ui 2>/dev/null); do
  if [ "$(readlink /proc/$p/exe 2>/dev/null)" = /usr/bin/mq_ui ]; then kill -9 "$p" 2>/dev/null; fi
done
# verify: no stock instance survived the prune (a failed kill must not report success)
stock=0
for p in $(pidof mq_ui 2>/dev/null); do
  if [ "$(readlink /proc/$p/exe 2>/dev/null)" = /usr/bin/mq_ui ]; then stock=1; fi
done
if [ "$stock" = 1 ]; then
  echo "ERROR: a stock mq_ui is still running after prune (check the device)" >&2
  exit 1
fi
if pidof mq_player >/dev/null 2>&1; then
  echo ">> deployed OK: /usr/data/mq_ui running; mq_player alive"
else
  echo ">> deployed: /usr/data/mq_ui running, but mq_player is NOT running (check the device)" >&2
fi
REMOTE
)
"${SSH[@]}" "root@$IP" "expected=$MD5
$remote" < "$BIN"
