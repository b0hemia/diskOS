#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

cd "$(dirname "$0")/.."
# Official Python 3.12.11 on Debian 11. Pin the image index and select linux/amd64.
image=docker.io/library/python@sha256:7cc929040c5e8cf6036c5099d62a83708427c131fb7a7c965b5ba51e995eea1c
usage='Usage: build/build-linux-onefile.sh --check | --wheelhouse DIRECTORY'
fail() { echo "FAIL: $*" >&2; exit 1; }

notice=licenses/PyInstaller-COPYING.txt
python3 -B - "$notice" <<'PY'
import sys
from pathlib import Path
sys.path.insert(0, "build")
from linux_onefile import check_notice
try:
    check_notice(Path(sys.argv[1]))
except (OSError, ValueError) as exc:
    sys.exit(f"REFUSING to build: {exc}")
PY
[ -s build/linux-build.lock ] || fail 'missing build/linux-build.lock'
vendor=vendor/linux-x86_64
[ ! -e "$vendor/lib" ] && [ ! -L "$vendor/lib" ] || fail "static Linux tools must not have $vendor/lib"

if [[ $# == 1 && $1 == --check ]]; then
    printf '%s\n' "$image (linux/amd64, Debian 11, glibc 2.31)" \
        'Lock: build/linux-build.lock. Output: dist/diskos-installer and inventory.'
    exit 0
fi
[[ $# == 2 && $1 == --wheelhouse ]] || fail "$usage"
wheelhouse=$(cd "$2" && pwd -P)
[ "$(uname -m)" = x86_64 ] || fail 'the Linux release build requires an x86-64 host'
git_read() { git --no-optional-locks "$@"; }
revision=$(git_read rev-parse --verify HEAD)
epoch=$(git_read show -s --format=%ct "$revision")
[ -z "$(git_read status --porcelain --untracked-files=no)" ] || fail 'commit the release inputs before building'
git_dir=$(git_read rev-parse --absolute-git-dir)
git_common=$(git_read rev-parse --path-format=absolute --git-common-dir)
for name in usbboot mksquashfs unsquashfs; do
    path="$vendor/$name"
    [ -f "$path" ] && [ -x "$path" ] && [ ! -L "$path" ] &&
        [[ "$(file -b "$path")" == *"x86-64"*"statically linked"* ]] ||
        fail "expected a regular static x86-64 tool: $path"
done
mkdir -p dist
# Fixed paths inside the container keep checkout paths out of the build.
work=$(mktemp -d "$PWD/dist/.linux-build.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
mkdir "$work/src" "$work/output"
git_read archive "$revision" | tar -xp -C "$work/src"
mkdir -p "$work/src/$vendor"
for name in usbboot usbboot.manifest mksquashfs unsquashfs; do
    cp -p -- "$vendor/$name" "$work/src/$vendor/$name"
done
python3 -B "$work/src/build/usbboot_manifest.py" check "$work/src" "$work/src/$vendor" linux-x86_64
podman run --rm --interactive --pull=never --network=none --platform linux/amd64 \
    --read-only --userns=keep-id --cap-drop=ALL --security-opt=no-new-privileges \
    -v "$work/src:/src:ro" -v "$git_dir:/git-dir:ro" -v "$git_common:/git-common:ro" \
    -v "$wheelhouse:/wheels:ro" -v "$work/output:/out:rw" -w /src \
    -e GIT_DIR=/git-dir -e GIT_COMMON_DIR=/git-common -e GIT_WORK_TREE=/src \
    -e SOURCE_DATE_EPOCH="$epoch" -e PYTHONHASHSEED=0 -e PYTHONDONTWRITEBYTECODE=1 \
    -e LC_ALL=C.UTF-8 -e TZ=UTC -e HOME=/out -e TMPDIR=/out/tmp \
    --entrypoint /bin/bash "$image" -es -- "$revision" <<'BUILD'
umask 022
test "$(getconf GNU_LIBC_VERSION)" = 'glibc 2.31'
test "$(dpkg --print-architecture)" = amd64
python -c 'import sys, tkinter; assert sys.version_info[:3] == (3, 12, 11); assert tkinter.TkVersion == 8.6'
mkdir /out/tmp
python -m venv /out/venv
/out/venv/bin/python -m pip --isolated install --disable-pip-version-check --no-cache-dir \
    --no-index --find-links=/wheels --require-hashes --only-binary=:all: -r build/linux-build.lock
/out/venv/bin/pyinstaller --clean --noconfirm --distpath /out/dist --workpath /out/work \
    build/diskos-installer.spec -- --linux-release --source-commit "$1"
BUILD
# Stage checks both the executable hash and every notice against the inventory.
# Publish the inventory last so mixed outputs fail validation.
rm -f -- dist/linux-onefile-inventory.json
rm -rf -- dist/linux-runtime
mv -- "$work/output/dist/linux-runtime" dist/
mv -- "$work/output/dist/diskos-installer" dist/
mv -- "$work/output/dist/linux-onefile-inventory.json" dist/
printf '%s\n' 'Built dist/diskos-installer and dist/linux-onefile-inventory.json'
