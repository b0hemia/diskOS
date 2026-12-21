#!/bin/bash
# setup-macos.sh - build vendor/macos-<arch>/ native tools from the pinned corresponding source.
# RUN THIS ON A MAC (build-time only; the shipped app needs none of this).
#
# Produces, for the Mac's current arch (arm64 or x86_64):
#   vendor/macos-<arch>/usbboot                 (compiled from ../src/usbboot)
#   vendor/macos-<arch>/mksquashfs, unsquashfs  (squashfs-tools 4.7.5, lzo/lz4/xz/zstd)
#   vendor/macos-<arch>/my_write6_dram.bin, disc_spl_lpddr3.bin  (device blobs)
#   vendor/macos-<arch>/lib/*.dylib             (bundled deps; load paths @loader_path)
#
# Every Mach-O is compiled AND linked for MACOS_MINIMUM below, so the tools run on that
# macOS and newer, not only on the macOS of the build Mac (issue 64: Homebrew bottles
# built on macOS 27 refused to load on 26.3).
#
# Build-time needs: Xcode Command Line Tools only (clang, make, otool, install_name_tool,
# codesign, python3). No Homebrew: every library is built here from the archives in
# corresponding-source/macos-arm64/, whose SHA-256 values are checked first.
# The END USER needs none of these - the app bundles everything.
set -euo pipefail
if [ "${DISKOS_MACOS_CLEAN_ENV:-}" != 1 ]; then
  exec /usr/bin/env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin LC_ALL=C \
    DISKOS_MACOS_CLEAN_ENV=1 KEEP_BUILD="${KEEP_BUILD:-0}" /bin/bash "$0" "$@"
fi
export CONFIG_SITE=/dev/null PKG_CONFIG=/usr/bin/false
cd "$(dirname "$0")/.."                       # installer/

# Must equal MACOS_MINIMUM in build/check_macos_minos.py (11.0 = first Apple Silicon
# macOS; the bundled python.org CPython/Tk framework has the same minimum).
MACOS_MINIMUM=11.0

ARCH=$(uname -m)
case "$ARCH" in
  arm64)  TAG=macos-arm64 ;;
  x86_64) TAG=macos-x86_64 ;;
  *) echo "unsupported macOS arch: $ARCH" >&2; exit 2 ;;
esac
OUT="vendor/$TAG"; LIB="$OUT/lib"
SRC="$(cd corresponding-source/macos-arm64 && pwd -P)"   # arch-neutral sources
echo ">> building $TAG in $OUT for macOS $MACOS_MINIMUM and newer"

# --- toolchain: Xcode Command Line Tools only ------------------------------
[ "$(uname -s)" = Darwin ] || { echo "ERROR: run this on a Mac." >&2; exit 2; }
for tool in xcrun make otool install_name_tool codesign shasum patch tar; do
  command -v "$tool" >/dev/null 2>&1 || {
    echo "ERROR: '$tool' missing. Install Xcode command line tools: xcode-select --install" >&2; exit 2; }
done
CLANG="$(xcrun --sdk macosx --find clang)" || {
  echo "ERROR: no clang. Run: xcode-select --install" >&2; exit 2; }
export MACOSX_DEPLOYMENT_TARGET="$MACOS_MINIMUM"
# The toolchain clang found by xcrun does not locate the SDK by itself once SDKROOT is cleared.
SDKROOT="$(xcrun --sdk macosx --show-sdk-path)" && [ -d "$SDKROOT" ] ||
  { echo "ERROR: no macOS SDK (xcrun --sdk macosx --show-sdk-path)" >&2; exit 2; }
export CLANG SDKROOT ARCH MACOS_MINIMUM

# --- pinned sources (values = corresponding-source/macos-arm64/README.md) ---
check_sha256() {   # $1 file, $2 expected sha256
  local got
  got="$(shasum -a 256 "$SRC/$1" | cut -d' ' -f1)" || { echo "ERROR: cannot read $SRC/$1" >&2; exit 2; }
  [ "$got" = "$2" ] || { echo "ERROR: $SRC/$1 sha256 $got != pinned $2" >&2; exit 2; }
}
check_sha256 squashfs-tools-4.7.5.tar.gz           547b7b7f4d2e44bf91b6fc554664850c69563701deab9fd9cd7e21f694c88ea6
check_sha256 squashfs-tools-4.7.5-f88f4a65.patch   3f3f568514c57fd50f508fef67e0e293a9668067801f42d4471b429a79bd1575
check_sha256 lzo-2.10.tar.gz                       c0f892943208266f9b6543b3ae308fab6284c5c90e627931446fb49b4221a072
check_sha256 libusb-1.0.30.tar.bz2                 fea36f34f9156400209595e300840767ab1a385ede1dc7ee893015aea9c6dbaf
check_sha256 lz4-1.10.0.tar.gz                     537512904744b35e232912055ccf8ec66d768639ff3abe5788d90d792ec5f48b
check_sha256 xz-5.8.4.tar.gz                       0014c7886930454fe8bd4228665b51af55eeae560ea135c9c4cd33f55b2591d9
check_sha256 zstd-1.5.7.tar.gz                     37d7284556b20954e56e1ca85b80226768902e2edabd3b649e9e72c0c9012ee3
echo "   pinned source archives: sha256 OK"

BUILD="$(mktemp -d /tmp/diskos-macos-native.XXXXXX)"
PREFIX="$BUILD/prefix"; LOGS="$BUILD/logs"; mkdir -p "$PREFIX" "$LOGS"
cleanup() {
  local rc=$?
  if [ "$rc" -ne 0 ] || [ "${KEEP_BUILD:-0}" = 1 ]; then
    echo ">> build directory kept for inspection: $BUILD (logs in $LOGS)" >&2
  else
    rm -rf -- "$BUILD"
  fi
}
trap cleanup EXIT
# A single compiler executable keeps Xcode/SDK paths with spaces out of make
# and configure's command-string parsing. Link only against explicit roots.
export CC="$BUILD/cc"
cat >"$CC" <<'COMPILER'
#!/bin/bash
set -eu
link=(-Wl,-Z -L"$SDKROOT/usr/lib" -F"$SDKROOT/System/Library/Frameworks")
for arg in "$@"; do
  case "$arg" in
    -c|-S|-E|-fsyntax-only|-M|-MM) link=(); break ;;
  esac
done
exec "$CLANG" -arch "$ARCH" -isysroot "$SDKROOT" \
  -mmacosx-version-min="$MACOS_MINIMUM" -Werror=unguarded-availability \
  "$@" ${link[@]+"${link[@]}"}
COMPILER
chmod +x "$CC"
JOBS="$(sysctl -n hw.ncpu 2>/dev/null || echo 4)"

step() {   # $1 log name, rest = command; output to the log, tail shown on failure
  local log="$LOGS/$1.log"; shift
  if ! "$@" >>"$log" 2>&1; then
    echo "ERROR: step failed: $*  (last lines of $log:)" >&2; tail -n 30 "$log" >&2; exit 2
  fi
}
unpack() { tar -xf "$SRC/$1" -C "$BUILD"; }

# --- libraries into a private prefix ----------------------------------------
echo ">> lzo 2.10";      unpack lzo-2.10.tar.gz
( cd "$BUILD/lzo-2.10"
  step lzo ./configure --prefix="$PREFIX" --enable-shared --disable-static --disable-dependency-tracking
  step lzo make -j"$JOBS"; step lzo make check; step lzo make install )

echo ">> xz 5.8.4 (liblzma)"; unpack xz-5.8.4.tar.gz
( cd "$BUILD/xz-5.8.4"
  # Same options as the pinned Homebrew formula (programs are built so "make check" runs in full).
  step xz ./configure --prefix="$PREFIX" --disable-static --disable-dependency-tracking \
      --disable-nls --disable-silent-rules
  step xz make -j"$JOBS"; step xz make check; step xz make install )

echo ">> lz4 1.10.0";    unpack lz4-1.10.0.tar.gz
( cd "$BUILD/lz4-1.10.0"
  step lz4 make -C lib -j"$JOBS" CC="$CC" PREFIX="$PREFIX" BUILD_STATIC=no liblz4
  step lz4 make -C lib CC="$CC" PREFIX="$PREFIX" BUILD_STATIC=no install )

echo ">> zstd 1.5.7";    unpack zstd-1.5.7.tar.gz
( cd "$BUILD/zstd-1.5.7"
  step zstd make -C lib -j"$JOBS" CC="$CC" PREFIX="$PREFIX" libzstd
  step zstd make -C lib CC="$CC" PREFIX="$PREFIX" install-shared install-includes )

echo ">> libusb 1.0.30"; unpack libusb-1.0.30.tar.bz2
( cd "$BUILD/libusb-1.0.30"
  # pipe2 exists only from macOS 27; with an 11.0 minimum libusb must use pipe + fcntl(FD_CLOEXEC).
  step libusb ./configure --prefix="$PREFIX" --disable-static --disable-dependency-tracking ac_cv_func_pipe2=no
  step libusb make -j"$JOBS"; step libusb make install )

# --- squashfs-tools (must support -comp lzo, to match the stock image) -------
echo ">> squashfs-tools 4.7.5 (+ Darwin patch f88f4a65)"; unpack squashfs-tools-4.7.5.tar.gz
( cd "$BUILD/squashfs-tools-4.7.5"
  step squashfs patch -p1 -i "$SRC/squashfs-tools-4.7.5-f88f4a65.patch"
  cd squashfs-tools
  step squashfs make -j"$JOBS" CC="$CC" EXTRA_CFLAGS="-std=gnu99 -I$PREFIX/include" \
      EXTRA_LDFLAGS="-L$PREFIX/lib" GZIP_SUPPORT=1 XZ_SUPPORT=1 LZMA_XZ_SUPPORT=1 \
      LZO_SUPPORT=1 LZ4_SUPPORT=1 ZSTD_SUPPORT=1 XATTR_SUPPORT=1 mksquashfs unsquashfs )

# --- fresh output tree (build outputs only; device blobs are copied below) ---
mkdir -p "$LIB"
rm -f -- "$OUT/usbboot" "$OUT/mksquashfs" "$OUT/unsquashfs" "$LIB"/*.dylib

echo ">> compiling usbboot (from src/usbboot/usbboot.c)"
"$CC" -O2 -std=c99 -Wall \
   "-I$PREFIX/include/libusb-1.0" \
   -o "$OUT/usbboot" src/usbboot/usbboot.c \
   "-L$PREFIX/lib" -lusb-1.0
cp "$BUILD/squashfs-tools-4.7.5/squashfs-tools/mksquashfs" "$OUT/mksquashfs"
cp "$BUILD/squashfs-tools-4.7.5/squashfs-tools/unsquashfs" "$OUT/unsquashfs"

# --- device blobs (arch-neutral) --------------------------------------------
cp flash/my_write6_dram.bin  "$OUT/my_write6_dram.bin"
cp flash/disc_spl_lpddr3.bin "$OUT/disc_spl_lpddr3.bin"

# Resolve both directory and file symlinks.
physical_file() {
  local path="$1" target directory hops=0
  while :; do
    directory="$(cd "$(dirname "$path")" && pwd -P)" || return 2
    path="$directory/$(basename "$path")"
    if [ ! -L "$path" ]; then
      [ -f "$path" ] || return 2
      printf '%s\n' "$path"
      return 0
    fi
    hops=$((hops + 1))
    [ "$hops" -le 40 ] || return 2
    target="$(readlink "$path")" || return 2
    case "$target" in
      /*) path="$target" ;;
      *) path="$directory/$target" ;;
    esac
  done
}

# --- bundle: copy every private-prefix dylib into $LIB, rewrite to @loader_path ---
PREFIX_REAL="$(cd "$PREFIX" && pwd -P)"
bundle() {   # $1 = Mach-O in $OUT or $LIB
  local file="$1" dep real name ref deps
  case "$file" in "$LIB"/*) ref='@loader_path/' ;; *) ref='@loader_path/lib/' ;; esac
  # Read all load paths first; the loop below rewrites the file.
  deps="$(otool -L "$file" | sed -e '1d' -e 's/^[[:space:]]*//' -e 's/ (compatibility version .*$//')"
  while IFS= read -r dep; do
    case "$dep" in
      ''|/usr/lib/*|/System/Library/*|@loader_path/*) continue ;;
    esac
    real="$(physical_file "$dep")" || { echo "ERROR: $file: unresolved dylib $dep" >&2; exit 3; }
    case "$real" in
      "$PREFIX_REAL"/lib/*|"$PREFIX"/lib/*) ;;
      *) echo "ERROR: $file links '$dep' from outside the pinned build (Homebrew or local)." >&2; exit 3 ;;
    esac
    name="$(basename "$real")"
    if [ ! -f "$LIB/$name" ]; then
      cp "$real" "$LIB/$name"; chmod 644 "$LIB/$name"
      install_name_tool -id "@loader_path/$name" "$LIB/$name"
      bundle "$LIB/$name"
    fi
    install_name_tool -change "$dep" "$ref$name" "$file"
  done <<< "$deps"
}
for b in usbboot mksquashfs unsquashfs; do echo ">> bundling dylibs for $b"; bundle "$OUT/$b"; done

# Exactly the five libraries the release stager allows (build/stage-release.sh MACOS_DYLIBS).
want="liblz4.1.10.0.dylib liblzma.5.dylib liblzo2.2.dylib libusb-1.0.0.dylib libzstd.1.5.7.dylib"
have="$(cd "$LIB" && ls -1 | sort | tr '\n' ' ' | sed 's/ $//')"
[ "$have" = "$want" ] || { echo "ERROR: bundled libraries are '$have', expected '$want'" >&2; exit 3; }

# --- ad-hoc sign (install_name_tool invalidates the linker signature) -------
for f in "$LIB"/*.dylib "$OUT/usbboot" "$OUT/mksquashfs" "$OUT/unsquashfs"; do
  codesign --force --sign - "$f"
  codesign --verify --strict "$f"
done

# --- verify: self-contained, no rpaths, minimum macOS -------------------------
echo
echo ">> verifying load commands (executables AND every bundled dylib):"
/usr/bin/python3 -I -B build/macos_links.py "$OUT" "$OUT/usbboot" --arch "$ARCH"
for f in "$OUT/usbboot" "$OUT/mksquashfs" "$OUT/unsquashfs" "$LIB"/*.dylib; do
  commands="$(otool -l "$f")"
  if grep -Eq '^[[:space:]]*cmd LC_RPATH[[:space:]]*$' <<< "$commands"; then
    echo "ERROR: $f contains an LC_RPATH" >&2; exit 3
  fi
done
echo "   clean - all deps bundled under $LIB"
/usr/bin/python3 -I -B build/check_macos_minos.py --max "$MACOS_MINIMUM" "$OUT"

# --- smoke tests of the final bundled layout ---------------------------------
echo ">> smoke tests"
"$OUT/usbboot" >/dev/null 2>&1 && rc=0 || rc=$?
[ "$rc" = 1 ] || { echo "ERROR: usbboot with no arguments exited $rc (expected 1, usage)" >&2; exit 4; }
tmp="$BUILD/smoke"; mkdir -p "$tmp/in"; head -c 200000 /dev/urandom > "$tmp/in/r"; awk 'BEGIN{for(i=0;i<20000;i++)print "diskos"}' > "$tmp/in/t"
for comp in lzo lz4 xz zstd gzip; do
  rm -rf "$tmp/out" "$tmp/t.sqfs"
  "$OUT/mksquashfs" "$tmp/in" "$tmp/t.sqfs" -comp "$comp" -noappend -no-progress >/dev/null ||
    { echo "ERROR: mksquashfs -comp $comp failed" >&2; exit 4; }
  "$OUT/unsquashfs" -no-progress -d "$tmp/out" "$tmp/t.sqfs" >/dev/null ||
    { echo "ERROR: unsquashfs ($comp) failed" >&2; exit 4; }
  cmp -s "$tmp/in/r" "$tmp/out/r" && cmp -s "$tmp/in/t" "$tmp/out/t" ||
    { echo "ERROR: squashfs $comp round trip changed the data" >&2; exit 4; }
done
echo "   usbboot usage OK; squashfs lzo/lz4/xz/zstd/gzip round trips OK"

# --- summary for the release record -------------------------------------------
echo
echo "== summary (send this block back) =="
echo "macOS build host: $(sw_vers -productVersion) $(uname -m); $(xcrun clang --version | sed -n 1p)"
echo "SDK: $(xcrun --show-sdk-version)  target minimum: $MACOS_MINIMUM"
echo "mksquashfs: $("$OUT/mksquashfs" -version 2>&1 | sed -n 1p)"
echo "libusb: $(sed -n 's/^Version: //p' "$PREFIX/lib/pkgconfig/libusb-1.0.pc")"
newer="$(cat "$LOGS"/*.log | grep -E 'is only available on macOS [0-9.]+ or newer' || true)"
echo "calls newer than macOS $MACOS_MINIMUM in library builds: $(printf '%s' "$newer" | grep -c . || true)"
[ -z "$newer" ] || { printf '%s\n' "$newer" >&2; echo "ERROR: a library calls an API newer than macOS $MACOS_MINIMUM (see above)." >&2; exit 5; }
for f in "$OUT/usbboot" "$OUT/mksquashfs" "$OUT/unsquashfs" "$LIB"/*.dylib; do
  minos="$(otool -l "$f" | awk '/LC_BUILD_VERSION/{b=1} b&&$1=="minos"&&!m{m=$2} END{print m}')"
  printf '%s  minos=%s  %s\n' "$(shasum -a 256 "$f" | cut -d' ' -f1)" "$minos" "$f"
done
echo "DONE: $OUT"
