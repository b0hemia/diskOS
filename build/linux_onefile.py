# SPDX-License-Identifier: GPL-3.0-or-later
"""Inventory the Linux CArchive and validate the release sidecars."""
import argparse
from functools import lru_cache
import hashlib
import json
from pathlib import Path
import posixpath
import re
import subprocess
import sysconfig

from usbboot_manifest import digest, regular, sha, unique
from verify_git_blobs import DEVICE, PAYLOAD

TARGET = 'linux-x86_64'
NATIVE = ('usbboot', 'mksquashfs', 'unsquashfs', *DEVICE)
EMBEDDED = {*(f'vendor/{TARGET}/{name}' for name in NATIVE),
            *(f'payload/{name}' for name in PAYLOAD)}
INVENTORY = 'linux-onefile-inventory.json'
RUNTIME_NOTICES = 'linux-runtime'
PYTHON_NOTICE = 'CPython-3.12.11-LICENSE.txt'
PLACEHOLDER = '[VERIFY] PLACEHOLDER ONLY - NOT THE PYINSTALLER LICENCE TEXT.'
NOTICES = (
    'PyInstaller-COPYING.txt', 'PSF-Python.txt', 'FTL-FreeType.txt',
    'BSD-3-Clause-pyusb.txt', 'pycryptodome-LICENSE.txt',
    'PyCryptodome-3.23.0-Native-NOTICES.txt', 'PyCryptodome-3.23.0-libtom-LICENSE.txt',
    'CC0-1.0-SipHash.txt', 'MPL-2.0-certifi.txt', 'MPL-2.0.txt',
    'MIT-platformdirs.txt', 'LGPL-2.1-libusb.txt', 'LGPL-2.1.txt', 'GPL-2.0.txt',
    'THIRD_PARTY_BUNDLED.md',
)
RUNTIME_RESOURCES = ('_tcl_data/init.tcl', '_tk_data/tk.tcl', 'certifi/cacert.pem')
NATIVE_TOOLS = ('usbboot', 'mksquashfs', 'unsquashfs')
CORE = ('libpython3.12.so', '_tkinter.', 'libtcl8.6.so', 'libtk8.6.so', '_raw_aes.')
SO = re.compile(r'\.so(?:\.[^/]+)?$')
HOST_USB = re.compile(r'^(?:libudev|libusb[^/]*|libopenusb)\.so(?:\.|$)')


def check_notice(path):
    text = regular(path).read_bytes()
    placeholder = (path.name == 'PyInstaller-COPYING.txt'
                   and PLACEHOLDER in text.decode('utf-8').splitlines())
    if not text.strip() or placeholder:
        raise ValueError(f'empty notice or placeholder marker: {path}')


def checked_path(name):
    if not re.fullmatch(r'[A-Za-z0-9_.+:-]+(?:/[A-Za-z0-9_.+:-]+)*', name) or (
            set(name.split('/')) & {'.', '..'}):
        raise ValueError(f'unsafe inventory path: {name}')
    return name


def checked_notice_name(name):
    if name != PYTHON_NOTICE and not re.fullmatch(
            r'[a-z0-9][a-z0-9+.-]+_[A-Za-z0-9][A-Za-z0-9.+_~-]*\.copyright', name):
        raise ValueError(f'unsafe runtime notice name: {name}')
    return name


@lru_cache(maxsize=None)
def debian_notice(path):
    # The dependency scanner can spell /usr/lib and /lib differently from dpkg.
    for candidate in dict.fromkeys((path, str(Path(path).resolve()), path.removeprefix('/usr'))):
        owner = subprocess.run(['dpkg-query', '-S', candidate], capture_output=True, text=True)
        if owner.returncode == 0:
            package = owner.stdout.strip().split(': ', 1)[0]
            version = subprocess.check_output(['dpkg-query', '-W', '-f=${Version}', package], text=True)
            name = package.split(':', 1)[0]
            # Underscores are outside Debian's version alphabet.
            version = version.replace(':', '_')
            return f'{name}_{version}.copyright', Path('/usr/share/doc', name, 'copyright')
    raise ValueError(f'no Debian package owns {path}')


def check_native_pins(source):
    lock = regular(source / 'build/linux-native.sha256').read_text(encoding='ascii')
    pins = dict(line.split('  ', 1)[::-1] for line in lock.splitlines())
    if len(lock.splitlines()) != len(NATIVE_TOOLS) or set(pins) != set(NATIVE_TOOLS):
        raise ValueError('expected three qualified Linux tool hashes in build/linux-native.sha256')
    for name, expected in pins.items():
        if not digest(expected) or sha(source / 'vendor' / TARGET / name) != expected:
            raise ValueError(f'qualified native tool hash mismatch: {name}')


def archive_reader(executable):
    from PyInstaller import __version__
    from PyInstaller.archive.readers import CArchiveReader

    if __version__ != '6.16.0':
        raise ValueError('Linux archive verification requires PyInstaller 6.16.0')
    return CArchiveReader(str(executable))


def write_inventory(executable, binaries, source_commit):
    # Read the finished CArchive, including its symlinks. Analysis supplies
    # source provenance for actual ELF bytes and their notices.
    out = executable.parent
    runtime = out / RUNTIME_NOTICES
    runtime.mkdir()
    archive = archive_reader(executable)
    sources = {dest: src for dest, src, kind in binaries if kind != 'SYMLINK'}
    stdlib = Path(sysconfig.get_path('stdlib'))
    python_license = stdlib / 'LICENSE.txt'
    so = {}
    for name in sorted(archive.toc):
        if name.startswith(f'vendor/{TARGET}/lib/'):
            raise ValueError(f'unexpected vendor library: {name}')
        if not SO.search(name):
            continue
        data = archive.extract(name)
        if archive.toc[name][-1] == 'n':
            target = data.rstrip(b'\0').decode('utf-8')
            so[name] = {'link': target}
            continue
        if not data.startswith(b'\x7fELF'):
            raise ValueError(f'expected ELF payload: {name}')
        source = sources[name]
        notice = None
        if source.startswith(('/lib/', '/usr/lib/')):
            notice, path = debian_notice(source)
        elif Path(source).is_relative_to(stdlib) or Path(name).name.startswith('libpython3.12.so'):
            notice, path = PYTHON_NOTICE, python_license
        elif not name.startswith('Crypto/'):
            raise ValueError(f'unmapped native library: {name} <- {source}')
        if notice:
            (runtime / checked_notice_name(notice)).write_bytes(path.read_bytes())
        so[name] = {'sha256': hashlib.sha256(data).hexdigest(), 'notice': notice}
    record = {
        'source_commit': source_commit,
        'executable_sha256': sha(executable),
        'shared_objects': so,
        'runtime_notices': {path.name: sha(path) for path in sorted(runtime.iterdir())},
        'embedded_inputs': {name: hashlib.sha256(archive.extract(name)).hexdigest()
                            for name in sorted(EMBEDDED)},
    }
    (out / INVENTORY).write_text(json.dumps(record, indent=2, sort_keys=True) + '\n', encoding='ascii')
    validate(out, Path.cwd(), source_commit)


def validate(out, source, revision):
    for name in ('LICENSE', 'NOTICE.md', *(f'licenses/{n}' for n in NOTICES)):
        check_notice(source / name)
    executable = regular(out / 'diskos-installer')
    with executable.open('rb') as stream:
        header = stream.read(20)
    if (not executable.stat().st_mode & 0o111 or header[:7] != b'\x7fELF\x02\x01\x01'
            or header[16:20] not in (b'\x02\0\x3e\0', b'\x03\0\x3e\0')):
        raise ValueError('diskos-installer must be an executable Linux x86-64 ELF')
    record = json.loads(regular(out / INVENTORY).read_text(encoding='ascii'), object_pairs_hook=unique)
    if record['source_commit'] != revision or record['executable_sha256'] != sha(executable):
        raise ValueError('inventory executable hash or release revision mismatch')
    notices = record['runtime_notices']
    runtime = out / RUNTIME_NOTICES
    if PYTHON_NOTICE not in notices or set(notices) != {p.name for p in runtime.iterdir()}:
        raise ValueError('incomplete runtime notice inventory')
    for name, expected in notices.items():
        path = runtime / checked_notice_name(name)
        if not digest(expected) or sha(path) != expected:
            raise ValueError(f'runtime notice hash mismatch: {name}')
        check_notice(path)
    shared = record['shared_objects']
    if not all(any(Path(name).name.startswith(prefix) for name in shared) for prefix in CORE):
        raise ValueError('missing CPython, Tk/Tcl or AES shared objects')
    for name, item in shared.items():
        if (not SO.search(checked_path(name)) or HOST_USB.match(Path(name).name)
                or name.startswith(f'vendor/{TARGET}/lib/')):
            raise ValueError(f'forbidden shared object: {name}')
        if set(item) == {'link'}:
            link = item['link']
            target = posixpath.normpath(posixpath.join(posixpath.dirname(name), link))
            if not re.fullmatch(r'[A-Za-z0-9_.+/-]+', link) or (
                    target not in shared or 'sha256' not in shared[target]):
                raise ValueError(f'invalid shared object link: {name}')
        elif (set(item) != {'sha256', 'notice'} or not digest(item['sha256'])
                or (item['notice'] not in notices
                    and (item['notice'] is not None or not name.startswith('Crypto/')))):
            raise ValueError(f'bad shared object digest or notice: {name}')
    if set(record['embedded_inputs']) != EMBEDDED:
        raise ValueError('incomplete embedded input inventory')
    for name, expected in record['embedded_inputs'].items():
        if not digest(expected) or sha(source / name) != expected:
            raise ValueError(f'embedded input hash mismatch: {name}')
    check_native_pins(source)
    archive = archive_reader(executable)
    if any(Path(name).stem == 'pyi_rth_usb' for name in archive.toc):
        raise ValueError('bundled USB runtime hook prevents host lookup')
    if not set(RUNTIME_RESOURCES) <= archive.toc.keys():
        raise ValueError('missing Tcl/Tk or certifi runtime resource')
    if any(name.startswith(f'vendor/{TARGET}/lib/') for name in archive.toc):
        raise ValueError('unexpected vendor library directory')
    if set(shared) != {name for name in archive.toc if SO.search(name)}:
        raise ValueError('shared object list differs from executable archive')
    for name, item in shared.items():
        data = archive.extract(name)
        if archive.toc[name][-1] == 'n':
            if item != {'link': data.rstrip(b'\0').decode('utf-8')}:
                raise ValueError(f'archive link mismatch: {name}')
        elif (not data.startswith(b'\x7fELF') or
              item.get('sha256') != hashlib.sha256(data).hexdigest()):
            raise ValueError(f'archive shared object hash mismatch: {name}')
    for name, expected in record['embedded_inputs'].items():
        if hashlib.sha256(archive.extract(name)).hexdigest() != expected:
            raise ValueError(f'archive embedded input hash mismatch: {name}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('archived_source', type=Path)
    parser.add_argument('revision')
    args = parser.parse_args()
    try:
        validate(args.output, args.archived_source, args.revision)
    except (OSError, ValueError, KeyError, TypeError, ImportError, RuntimeError) as exc:
        parser.exit(1, f'Linux onefile inventory: {exc}\n')
