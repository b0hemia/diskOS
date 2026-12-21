# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline checks of vendor/setup-macos.sh (issue 64): pinned sources, one macOS minimum, no Homebrew.

Replaces test_macos_brew_version.py, whose Homebrew keg/provenance functions no longer exist.
"""
import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = Path(os.environ.get('DISKOS_SETUP_MACOS_SCRIPT', ROOT / 'vendor/setup-macos.sh'))
SOURCE = SCRIPT.read_text()
SOURCES = ROOT / 'corresponding-source/macos-arm64'
sys.path.insert(0, str(ROOT / 'build'))
import check_macos_minos  # noqa: E402


def pins():
    return dict(re.findall(r'^check_sha256 (\S+)\s+([0-9a-f]{64})$', SOURCE, re.M))


class SetupMacosTests(unittest.TestCase):
    def group(self, pattern, text, flags=0):
        match = re.search(pattern, text, flags)
        self.assertIsNotNone(match, 'pattern not found: ' + pattern)
        assert match is not None
        return match[1]

    def test_minimum_matches_release_check(self):
        found = re.findall(r'^MACOS_MINIMUM=(\S+)$', SOURCE, re.M)
        self.assertEqual(found, [check_macos_minos.MACOS_MINIMUM])

    def test_compiler_targets_the_minimum_for_compile_and_link(self):
        self.assertRegex(SOURCE, r'(?m)^export MACOSX_DEPLOYMENT_TARGET="\$MACOS_MINIMUM"$')
        self.assertIn('export CC="$BUILD/cc"', SOURCE)
        self.assertIn('-mmacosx-version-min="$MACOS_MINIMUM" -Werror=unguarded-availability', SOURCE)
        self.assertIn('-isysroot "$SDKROOT"', SOURCE)
        self.assertIn('ac_cv_func_pipe2=no', self.group(r'(step libusb ./configure[^\n]*)', SOURCE))
        # Every compile and link goes through $CC: no bare cc/clang/gcc invocation.
        self.assertNotRegex(SOURCE, r'(?m)^\s*(cc|clang|gcc)\s')
        for tool in ('lz4', 'zstd', 'squashfs'):
            self.assertRegex(SOURCE, r'step %s make [^\n]*CC="\$CC"' % tool)

    def test_no_homebrew(self):
        code = '\n'.join(line for line in SOURCE.splitlines() if not line.lstrip().startswith('#'))
        self.assertNotRegex(code, r'\bbrew\b|dylibbundler|/opt/homebrew|Cellar')
        self.assertIn('/usr/bin/env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin', SOURCE)
        self.assertIn('CONFIG_SITE=/dev/null PKG_CONFIG=/usr/bin/false', SOURCE)
        self.assertIn('link=(-Wl,-Z ', SOURCE)

    def test_every_source_archive_is_pinned_and_matches(self):
        table = dict(re.findall(r'^\| `([^`]+)` \|[^\n]*`([0-9a-f]{64})` \|$',
                                (SOURCES / 'README.md').read_text(), re.M))
        self.assertEqual(pins(), table)
        for name, digest in pins().items():
            self.assertEqual(hashlib.sha256((SOURCES / name).read_bytes()).hexdigest(), digest, name)

    def test_bundled_library_names_match_release_stager(self):
        stager = (ROOT / 'build/stage-release.sh').read_text()
        staged = self.group(r'^MACOS_DYLIBS=\(([^)]*)\)', stager, re.M).split()
        wanted = self.group(r'^want="([^"]*)"$', SOURCE, re.M).split()
        self.assertEqual(sorted(staged), wanted)

    def test_verifies_minimum_and_smoke_tests_final_layout(self):
        minos = SOURCE.index('build/check_macos_minos.py --max "$MACOS_MINIMUM" "$OUT"')
        self.assertLess(SOURCE.index('codesign --verify --strict'), minos)
        self.assertLess(minos, SOURCE.index('>> smoke tests'))
        for comp in ('lzo', 'lz4', 'xz', 'zstd'):
            self.assertIn(comp, self.group(r'for comp in ([^;]*);', SOURCE).split())

    def scratch(self):
        directory = tempfile.TemporaryDirectory(prefix='macos-pins-')
        self.addCleanup(directory.cleanup)
        return Path(directory.name)

    def shell_function(self, name):
        return self.group(r'(^' + name + r'\(\) \{[^\n]*\n.*?^\})', SOURCE, re.M | re.S)

    def run_shell(self, work, code, *args, **env):
        return subprocess.run(
            ['/bin/bash', '-c', 'set -euo pipefail\n' + code, 'setup-macos-test', *args],
            cwd=work, env={'PATH': os.defpath, 'LC_ALL': 'C', 'TMPDIR': str(work), **env},
            capture_output=True, text=True, timeout=10,
        )

    def test_check_sha256(self):
        checks = list(re.finditer(r'^check_sha256 \S+\s+[0-9a-f]{64}$', SOURCE, re.M))
        uses = list(re.finditer(
            r'\bunpack\s+([^\s;]+)|\bstep squashfs patch [^\n]*"\$SRC/([^"]+)"',
            SOURCE,
        ))
        self.assertTrue(checks)
        self.assertTrue(uses)
        self.assertEqual({use[1] or use[2] for use in uses}, set(pins()))
        self.assertLess(checks[-1].end(), uses[0].start())

        work = self.scratch()
        original = b'pinned contents\n'
        altered = b'altered contents\n'
        expected = hashlib.sha256(original).hexdigest()
        actual = hashlib.sha256(altered).hexdigest()
        (work / 'matching').write_bytes(original)
        (work / 'altered').write_bytes(altered)
        code = self.shell_function('check_sha256') + '\ncheck_sha256 "$1" "$2"'
        cases = (
            ('matching', 0, ''),
            ('altered', 2, f'ERROR: {work / "altered"} sha256 {actual} != pinned {expected}'),
            ('missing', 2, f'ERROR: cannot read {work / "missing"}'),
        )
        for name, status, diagnostic in cases:
            with self.subTest(file=name):
                result = self.run_shell(work, code, name, expected, SRC=str(work))
                self.assertEqual(result.returncode, status, result.stderr)
                if diagnostic:
                    self.assertIn(diagnostic, result.stderr.splitlines())
                else:
                    self.assertEqual(result.stderr, '')

    def test_dylib_provenance(self):
        work = self.scratch().resolve()
        prefix = work / 'prefix with spaces'
        libs = prefix / 'lib'
        libs.mkdir(parents=True)
        first, second = libs / 'libfirst.dylib', libs / 'libsecond.dylib'
        alias = libs / 'libfirst-alias.dylib'
        alias.symlink_to(first.name)
        external = prefix.with_name(prefix.name + '-external') / 'lib' / 'libexternal.dylib'
        external.parent.mkdir(parents=True)
        (libs / 'external-dir').symlink_to(external.parent, target_is_directory=True)
        escape = libs / 'libescape.dylib'
        escape.symlink_to(f'external-dir/{external.name}')
        for library in (first, second, external):
            library.write_text(library.name)

        physical_file = self.shell_function('physical_file')
        resolved = self.run_shell(work, physical_file + '\nphysical_file "$1"', str(alias))
        self.assertEqual(resolved.returncode, 0, resolved.stderr)
        self.assertEqual(resolved.stdout.splitlines(), [str(first)])

        fakes = r'''
otool() {
  [ "$#" = 2 ] && [ "$1" = -L ] || return 99
  printf '%s:\n' "$2"
  while IFS= read -r dep; do
    printf '\t%s (compatibility version 1.0.0, current version 1.0.0)\n' "$dep"
  done < "$DEPS/${2##*/}"
}
install_name_tool() {
  printf '%s\0' "$@" >> "$REWRITES"
}
cp() {
  printf '%s\n' "$1"
  command cp "$@"
}
'''
        prefix_real = self.group(r'(^PREFIX_REAL=[^\n]+)', SOURCE, re.M)
        code = '\n'.join((fakes, physical_file, prefix_real, self.shell_function('bundle'),
                          'bundle "$1"'))
        missing = libs / 'libmissing.dylib'
        system = ('/usr/lib/libSystem.B.dylib',
                  '/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation')
        cases = (
            ('in-prefix and system', (*system, alias), (), (first,), '', None),
            ('external', (external,), (), (), 'from outside the pinned build', external),
            ('missing', (missing,), (), (), 'unresolved dylib', missing),
            ('transitive escape', (alias,), (escape,), (first,),
             'from outside the pinned build', escape),
            ('cycle', (alias,), (second,), (first, second), '', None),
        )
        for case, root_deps, first_deps, copied, diagnostic, offending in cases:
            with self.subTest(case=case):
                output = work / case
                bundle_lib = output / 'lib'
                bundle_lib.mkdir(parents=True)
                binary = output / 'usbboot'
                binary.touch()
                deps = output / 'deps'
                deps.mkdir()
                for name, paths in ((binary.name, root_deps), (first.name, first_deps),
                                    (second.name, (alias,)), (external.name, ())):
                    (deps / name).write_text(''.join(f'{dep}\n' for dep in paths))
                rewrites = output / 'rewrites'
                rewrites.touch()
                result = self.run_shell(work, code, str(binary), PREFIX=str(prefix),
                                        LIB=str(bundle_lib), DEPS=str(deps),
                                        REWRITES=str(rewrites))
                expected_rewrites = []
                if first in copied:
                    expected_rewrites += ['-id', f'@loader_path/{first.name}',
                                          str(bundle_lib / first.name)]
                if second in copied:
                    expected_rewrites += [
                        '-id', f'@loader_path/{second.name}', str(bundle_lib / second.name),
                        '-change', str(alias), f'@loader_path/{first.name}', str(bundle_lib / second.name),
                        '-change', str(second), f'@loader_path/{second.name}', str(bundle_lib / first.name),
                    ]
                if not offending:
                    expected_rewrites += ['-change', str(alias), f'@loader_path/lib/{first.name}', str(binary)]
                self.assertEqual(rewrites.read_bytes(),
                                 b''.join(os.fsencode(arg) + b'\0' for arg in expected_rewrites))
                self.assertCountEqual(result.stdout.splitlines(), list(map(str, copied)))
                self.assertCountEqual(list(bundle_lib.iterdir()),
                                      [bundle_lib / path.name for path in copied])
                for path in copied:
                    self.assertEqual((bundle_lib / path.name).read_bytes(), path.read_bytes())
                self.assertEqual(result.returncode, 3 if offending else 0, result.stderr)
                if offending:
                    self.assertIn(diagnostic, result.stderr)
                    self.assertIn(str(offending), result.stderr)
                    caller = bundle_lib / first.name if case == 'transitive escape' else binary
                    self.assertIn(f'ERROR: {caller}', result.stderr)
                else:
                    self.assertEqual(result.stderr, '')

    def test_usbboot_compile_preserves_spaced_arguments(self):
        work = self.scratch()
        prefix = work / 'private prefix'
        output = work / 'build output'
        compiler = work / 'fake compiler'
        compiler.write_text('#!/bin/bash\nprintf \'%s\\0\' "$@"\n')
        compiler.chmod(0o755)
        code = self.group(r'^echo ">> compiling usbboot[^\n]*"\n((?:[^\n]*\\\n)*[^\n]+)',
                          SOURCE, re.M)
        result = self.run_shell(work, code, CC=str(compiler), PREFIX=str(prefix), OUT=str(output))
        self.assertEqual(result.returncode, 0, result.stderr)
        args = result.stdout.split('\0')
        self.assertIn(f'-I{prefix}/include/libusb-1.0', args)
        self.assertIn(f'-L{prefix}/lib', args)
        self.assertIn('-o', args)
        self.assertEqual(args[args.index('-o') + 1], str(output / 'usbboot'))


if __name__ == '__main__':
    unittest.main()
