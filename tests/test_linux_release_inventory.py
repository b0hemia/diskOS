# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline fixtures for the Linux freeze sidecars and build preflight."""
import copy
import importlib.util
import json
import hashlib
import struct
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location('linux_onefile', ROOT / 'build/linux_onefile.py')
onefile = importlib.util.module_from_spec(SPEC)
with patch('sys.path', [str(ROOT / 'build'), *sys.path]):
    SPEC.loader.exec_module(onefile)

DEBIAN_NOTICE = 'libstdc++6_1_12.2.0-1~deb12u1+b1.copyright'


def fixture(source, dist, revision):
    for name in onefile.NOTICES:
        path = source / 'licenses' / name
        path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / 'licenses' / name, path)
    for name in ('LICENSE', 'NOTICE.md', 'README.md', 'udev/70-diskos-maskrom.rules',
                 'install-udev.sh'):
        path = source / name
        path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / name, path)
    for name in onefile.EMBEDDED:
        path = source / name
        if not path.exists():
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(f'fixture for {name}\n')
    runtime = dist / onefile.RUNTIME_NOTICES
    runtime.mkdir(parents=True)
    for name in (onefile.PYTHON_NOTICE, 'libtk8.6_8.6.11-2.copyright', DEBIAN_NOTICE):
        (runtime / name).write_text(f'fixture notice for {name}\n')
    executable = dist / 'diskos-installer'
    lock = source / 'build/linux-native.sha256'
    lock.parent.mkdir(exist_ok=True)
    lock.write_text(''.join(f'{onefile.sha(source / "vendor" / onefile.TARGET / name)}  {name}\n'
                            for name in onefile.NATIVE_TOOLS))
    record = {
        'source_commit': revision,
        'embedded_inputs': {name: onefile.sha(source / name) for name in onefile.EMBEDDED},
        'runtime_notices': {p.name: onefile.sha(p) for p in runtime.iterdir()},
        'shared_objects': {
            'libpython3.12.so.1.0': {'sha256': '1' * 64, 'notice': onefile.PYTHON_NOTICE},
            'python3.12/lib-dynload/_tkinter.cpython-312-x86_64-linux-gnu.so':
                {'sha256': '2' * 64, 'notice': onefile.PYTHON_NOTICE},
            'libtk8.6.so': {'sha256': '3' * 64, 'notice': 'libtk8.6_8.6.11-2.copyright'},
            'libtcl8.6.so': {'sha256': '4' * 64, 'notice': 'libtk8.6_8.6.11-2.copyright'},
            'Crypto/Cipher/_raw_aes.abi3.so': {'sha256': '5' * 64, 'notice': None},
            'libstdc++.so.6': {'sha256': '6' * 64, 'notice': DEBIAN_NOTICE},
            'libpython3.12.so': {'link': 'libpython3.12.so.1.0'},
        },
    }
    data = bytearray()
    toc = bytearray()

    def add(name, contents, kind):
        encoded = name.encode('ascii') + b'\0'
        toc.extend(struct.pack('!IIIIBc', 18 + len(encoded), len(data), len(contents),
                               len(contents), 0, kind) + encoded)
        data.extend(contents)

    for name, item in record['shared_objects'].items():
        if 'link' in item:
            add(name, item['link'].encode('ascii') + b'\0', b'n')
        else:
            contents = b'\x7fELF' + name.encode('ascii')
            item['sha256'] = hashlib.sha256(contents).hexdigest()
            add(name, contents, b'b')
    for name in sorted(onefile.EMBEDDED):
        add(name, (source / name).read_bytes(), b'x')
    for name in onefile.RUNTIME_RESOURCES:
        add(name, b'resource', b'x')
    cookie = struct.pack('!8sIIII64s', b'MEI\014\013\012\013\016', len(data) + len(toc) + 88,
                         len(data), len(toc), 312, b'libpython3.12.so.1.0')
    executable.write_bytes(b'\x7fELF\x02\x01\x01' + b'\0' * 9 + b'\x03\0\x3e\0' + data + toc + cookie)
    executable.chmod(0o755)
    record['executable_sha256'] = onefile.sha(executable)
    (dist / onefile.INVENTORY).write_text(json.dumps(record))
    return record


class DebianNotices(unittest.TestCase):
    def test_package_punctuation_in_notice_names(self):
        self.addCleanup(onefile.debian_notice.cache_clear)
        cases = (
            ('liblzma.so.5', 'liblzma5', '5.2.5-2.1~deb11u1',
             'liblzma5_5.2.5-2.1~deb11u1.copyright'),
            ('libstdc++.so.6', 'libstdc++6', '1:12.2.0-1~deb12u1+b1', DEBIAN_NOTICE),
        )
        for soname, package, version, expected in cases:
            source = f'/usr/lib/x86_64-linux-gnu/{soname}'
            owner = subprocess.CompletedProcess([], 0, stdout=f'{package}:amd64: {source}\n')
            with (
                self.subTest(package=package),
                patch.object(onefile.subprocess, 'run', return_value=owner),
                patch.object(onefile.subprocess, 'check_output', return_value=version) as query,
            ):
                name, path = onefile.debian_notice(source)
                self.assertEqual(name, expected)
                self.assertEqual(onefile.checked_notice_name(name), expected)
                self.assertEqual(path, Path('/usr/share/doc', package, 'copyright'))
                query.assert_called_once_with(
                    ['dpkg-query', '-W', '-f=${Version}', f'{package}:amd64'], text=True)

    def test_notice_names_are_safe_basenames(self):
        for name in ('../' + DEBIAN_NOTICE, '-' + DEBIAN_NOTICE,
                     r'dir\libstdc++6_12.copyright', 'libstdc++6_1:12.copyright'):
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, 'unsafe runtime notice'):
                onefile.checked_notice_name(name)
        with self.assertRaisesRegex(ValueError, 'unsafe inventory path'):
            onefile.checked_path('libexample~1.so')


class ReleaseInventory(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.source = Path(temp.name) / 'source'
        self.dist = Path(temp.name) / 'dist'
        self.revision = '1' * 40
        self.record = fixture(self.source, self.dist, self.revision)

    @unittest.skipUnless(importlib.util.find_spec('PyInstaller'), 'requires locked PyInstaller')
    def test_inventory_and_embedded_inputs(self):
        onefile.validate(self.dist, self.source, self.revision)
        inventory = self.dist / onefile.INVENTORY
        wrong = copy.deepcopy(self.record)
        del wrong['shared_objects']['libpython3.12.so']
        inventory.write_text(json.dumps(wrong))
        with self.assertRaisesRegex(ValueError, 'shared object list differs'):
            onefile.validate(self.dist, self.source, self.revision)
        inventory.write_text(json.dumps(self.record))
        with self.assertRaisesRegex(ValueError, 'release revision mismatch'):
            onefile.validate(self.dist, self.source, '2' * 40)
        (self.source / f'vendor/{onefile.TARGET}/usbboot').write_text('different tool')
        with self.assertRaisesRegex(ValueError, 'embedded input hash mismatch'):
            onefile.validate(self.dist, self.source, self.revision)
        with (self.dist / 'diskos-installer').open('ab') as stream:
            stream.write(b'modified')
        with self.assertRaisesRegex(ValueError, 'executable hash'):
            onefile.validate(self.dist, self.source, self.revision)

    def test_missing_tk_and_forbidden_libraries(self):
        for bad in ('libudev.so.1', 'libusb-1.0.so.0', f'vendor/{onefile.TARGET}/lib/extra.so',
                    '../outside.so'):
            record = copy.deepcopy(self.record)
            record['shared_objects'][bad] = {'link': 'libtk8.6.so'}
            with self.subTest(bad=bad), self.assertRaisesRegex(ValueError, 'forbidden|unsafe'):
                (self.dist / onefile.INVENTORY).write_text(json.dumps(record))
                onefile.validate(self.dist, self.source, self.revision)
        del self.record['shared_objects']['libtk8.6.so']
        (self.dist / onefile.INVENTORY).write_text(json.dumps(self.record))
        with self.assertRaisesRegex(ValueError, 'missing CPython, Tk/Tcl or AES'):
            onefile.validate(self.dist, self.source, self.revision)

    def test_notice_rejections(self):
        notice = self.dist / onefile.RUNTIME_NOTICES / onefile.PYTHON_NOTICE
        notice.write_text('different licence')
        with self.assertRaisesRegex(ValueError, 'runtime notice hash mismatch'):
            onefile.validate(self.dist, self.source, self.revision)
        notice.unlink()
        with self.assertRaisesRegex(ValueError, 'incomplete runtime notice'):
            onefile.validate(self.dist, self.source, self.revision)

    def test_offline_build_preflight(self):
        build_script = self.source / 'build/build-linux-onefile.sh'
        build_script.parent.mkdir(exist_ok=True)
        for name in ('linux-build.lock', build_script.name, 'linux_onefile.py',
                     'usbboot_manifest.py', 'verify_git_blobs.py', 'deterministic_zip.py'):
            shutil.copyfile(ROOT / 'build' / name, build_script.with_name(name))
        env = dict(os.environ, PATH='/usr/bin:/bin')
        result = subprocess.run(['bash', build_script, '--check'], capture_output=True, text=True, env=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(result.stdout, r'@sha256:[0-9a-f]{64}')
        self.assertIn('glibc 2.31', result.stdout)
        notice = self.source / 'licenses/PyInstaller-COPYING.txt'
        notice.write_bytes((onefile.PLACEHOLDER + '\r\n').encode('ascii'))
        result = subprocess.run(['bash', build_script, '--check'], capture_output=True, text=True, env=env)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('placeholder marker', result.stderr)
        with self.assertRaisesRegex(ValueError, 'placeholder marker'):
            onefile.validate(self.dist, self.source, self.revision)


if __name__ == '__main__':
    unittest.main()
