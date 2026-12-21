#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Fail if any bundled macOS Mach-O needs a newer macOS than the stated minimum.

Runs on Linux (pure Python, no otool). Scans directories, .app bundles and
.tar.gz/.tgz/.tar archives. Reads LC_BUILD_VERSION (platform macOS) or
LC_VERSION_MIN_MACOSX from every thin Mach-O and every slice of a fat
(universal) file. Also rejects known macOS 27 imports found in LC_SYMTAB
when targeting a lower version.

    check_macos_minos.py [--max 11.0] PATH [PATH ...]

The default --max is MACOS_MINIMUM below: the single place the shipped macOS
minimum is stated (11.0 = first Apple Silicon macOS, same as the bundled
python.org CPython/Tk framework).

Exit 0: every Mach-O found has a minimum <= --max.
Exit 1: at least one file needs a newer macOS, has no macOS version command,
        or no Mach-O was found at all (an empty scan is never a pass).
Exit 2: usage or unreadable input.
"""
import argparse
import os
from pathlib import Path
import posixpath
import struct
import sys
import tarfile

MH_MAGIC_64 = 0xfeedfacf
FAT_MAGIC = 0xcafebabe       # stored big-endian
FAT_MAGIC_64 = 0xcafebabf
THIN_FORMATS = {
    b'\xce\xfa\xed\xfe': ('<', 28),
    b'\xcf\xfa\xed\xfe': ('<', 32),
    b'\xfe\xed\xfa\xce': ('>', 28),
    b'\xfe\xed\xfa\xcf': ('>', 32),
}
FAT_FORMATS = {
    b'\xca\xfe\xba\xbe': ('>', 'iiIII'),
    b'\xca\xfe\xba\xbf': ('>', 'iiQQII'),
    b'\xbe\xba\xfe\xca': ('<', 'iiIII'),
    b'\xbf\xba\xfe\xca': ('<', 'iiQQII'),
}
LC_SYMTAB = 0x02
MACOS_27_IMPORTS = {b'_pipe2', b'_dup3'}
LC_VERSION_MIN_MACOSX = 0x24
LC_BUILD_VERSION = 0x32
PLATFORM_MACOS = 1
MACOS_MINIMUM = '11.0'


def parse_version(text):
    parts = text.split('.')
    if not 1 <= len(parts) <= 3 or not all(p.isdigit() for p in parts):
        raise argparse.ArgumentTypeError('version must look like 11.0 or 11.0.0: ' + text)
    nums = [int(p) for p in parts] + [0] * (3 - len(parts))
    return (nums[0], nums[1], nums[2])


def unpack_version(v):
    return (v >> 16, (v >> 8) & 0xff, v & 0xff)


def show(t):
    return '%d.%d.%d' % t


def known_imports(data, endian, wide, symoff, nsyms, stroff, strsize):
    entry = struct.Struct(endian + ('IBBHQ' if wide else 'IBBHI'))
    strend = stroff + strsize
    if symoff + nsyms * entry.size > len(data) or strend > len(data):
        raise ValueError('symbol table runs past end of slice')
    for off in range(symoff, symoff + nsyms * entry.size, entry.size):
        index, kind, _sect, _desc, value = entry.unpack_from(data, off)
        if kind != 1 or value:
            continue
        start = stroff + index
        if start >= strend:
            raise ValueError('undefined symbol outside string table')
        end = data.find(b'\0', start, strend)
        if end < 0:
            raise ValueError('unterminated undefined symbol')
        name = data[start:end]
        if name in MACOS_27_IMPORTS:
            yield name.decode('ascii')


def thin_minos(data):
    """Return the version commands and known newer imports in one slice."""
    endian, header = THIN_FORMATS[data[:4]]
    if len(data) < header:
        raise ValueError('truncated Mach-O header')
    ncmds, sizeofcmds = struct.unpack_from(endian + 'II', data, 16)
    off, end = header, header + sizeofcmds
    if end > len(data):
        raise ValueError('load commands run past end of slice')
    found, imports = [], set()
    for _ in range(ncmds):
        if off + 8 > end:
            raise ValueError('truncated load command')
        cmd, size = struct.unpack_from(endian + 'II', data, off)
        if size < 8 or size % (8 if header == 32 else 4) or off + size > end:
            raise ValueError('bad load command size')
        if cmd == LC_BUILD_VERSION:
            if size < 24:
                raise ValueError('short LC_BUILD_VERSION')
            platform, minos, _sdk, ntools = struct.unpack_from(endian + 'IIII', data, off + 8)
            if size != 24 + 8 * ntools:
                raise ValueError('bad LC_BUILD_VERSION tool table')
            if platform == PLATFORM_MACOS:
                found.append(('build_version', unpack_version(minos)))
        elif cmd == LC_VERSION_MIN_MACOSX:
            if size != 16:
                raise ValueError('bad LC_VERSION_MIN_MACOSX size')
            (minos,) = struct.unpack_from(endian + 'I', data, off + 8)
            found.append(('version_min', unpack_version(minos)))
        elif cmd == LC_SYMTAB:
            if size != 24:
                raise ValueError('bad LC_SYMTAB size')
            args = struct.unpack_from(endian + 'IIII', data, off + 8)
            imports.update(known_imports(data, endian, header == 32, *args))
        off += size
    if off != end:
        raise ValueError('load commands do not fill sizeofcmds')
    return found, imports


def macho_slices(data):
    """Yield (label, (version commands, known newer imports)) per slice."""
    magic = data[:4]
    if magic in THIN_FORMATS:
        yield '', thin_minos(data)
    elif magic in FAT_FORMATS:
        endian, fmt = FAT_FORMATS[magic]
        arch = struct.Struct(endian + fmt)
        (nfat,) = struct.unpack_from(endian + 'I', data, 4)
        table_end = 8 + arch.size * nfat
        if not nfat or table_end > len(data):
            raise ValueError('bad fat architecture table')
        spans = []
        for i in range(nfat):
            cpu, _sub, offset, size, align, *_reserved = arch.unpack_from(data, 8 + arch.size * i)
            end = offset + size
            if (size < 4 or offset < table_end or end > len(data)
                    or align > 63 or offset % (1 << align)):
                raise ValueError('invalid fat slice extent or alignment')
            image = data[offset:end]
            if image[:4] not in THIN_FORMATS:
                raise ValueError('fat slice does not start with a thin Mach-O')
            slice_endian, _header = THIN_FORMATS[image[:4]]
            if struct.unpack_from(slice_endian + 'i', image, 4)[0] != cpu:
                raise ValueError('fat slice CPU disagrees with architecture table')
            spans.append((offset, end))
            yield 'cpu=0x%x' % (cpu & 0xffffffff), thin_minos(image)
        spans.sort()
        if any(left[1] > right[0] for left, right in zip(spans, spans[1:])):
            raise ValueError('overlapping fat slices')


def tar_members(tar):
    entries = {}
    for member in tar.getmembers():
        name = posixpath.normpath(member.name)
        if (name.startswith('/') or '..' in member.name.split('/') or name in entries):
            raise tarfile.TarError('invalid or duplicate archive member: ' + member.name)
        if not (member.isdir() or member.isfile() or member.issym() or member.islnk()):
            raise tarfile.TarError('unsupported archive member: ' + member.name)
        entries[name] = member
    for name, member in entries.items():
        if not (member.issym() or member.islnk()):
            continue
        pending, parts, hops = name.split('/'), [], 0
        while pending:
            part = pending.pop(0)
            if part in ('', '.'):
                continue
            if part == '..':
                if not parts:
                    raise tarfile.TarError('external archive link: ' + name)
                parts.pop()
                continue
            node = entries.get('/'.join([*parts, part]))
            if node is None or not (node.issym() or node.islnk()):
                parts.append(part)
                continue
            hops += 1
            if hops > 40 or not node.linkname or node.linkname.startswith('/'):
                raise tarfile.TarError('invalid archive link: ' + name)
            if node.islnk():
                parts = []
            pending[:0] = node.linkname.split('/')
        target = entries.get('/'.join(parts))
        if target is None or (member.islnk() and not target.isfile()):
            raise tarfile.TarError('missing archive link target: ' + name)
    return entries.values()


def walk_error(exc):
    raise exc


def iter_inputs(paths):
    """Yield (display_name, bytes) for every regular file below each input."""
    for path in paths:
        if os.path.isfile(path) and path.endswith(('.tar.gz', '.tgz', '.tar')):
            with tarfile.open(path) as tar:
                for member in tar_members(tar):
                    if member.isfile():
                        handle = tar.extractfile(member)
                        if handle is None:
                            raise tarfile.TarError('cannot read ' + path + '!' + member.name)
                        with handle:
                            yield path + '!' + member.name, handle.read()
        elif os.path.isdir(path):
            scan_root = Path(path).resolve(strict=True)
            for root, dirs, files in os.walk(path, onerror=walk_error):
                dirs.sort()
                for name in [*dirs, *files]:
                    entry = Path(root, name)
                    if entry.is_symlink():
                        try:
                            resolved = entry.resolve(strict=True)
                            if (os.path.isabs(os.readlink(entry))
                                    or (resolved != scan_root and scan_root not in resolved.parents)):
                                raise OSError('external bundle symlink: ' + str(entry))
                        except RuntimeError as exc:
                            raise OSError(str(exc)) from exc
                for name in sorted(files):
                    full = os.path.join(root, name)
                    if os.path.islink(full) or not os.path.isfile(full):
                        continue
                    with open(full, 'rb') as handle:
                        yield full, handle.read()
        elif os.path.isfile(path):
            with open(path, 'rb') as handle:
                yield path, handle.read()
        else:
            raise OSError('no such file or directory: ' + path)


def check(paths, maximum, out=sys.stdout):
    bad, count = [], 0
    for name, data in iter_inputs(paths):
        try:
            slices = list(macho_slices(data))
        except (ValueError, struct.error) as exc:
            bad.append('%s: unreadable Mach-O (%s)' % (name, exc))
            continue
        for label, (found, imports) in slices:
            count += 1
            where = name + (' [' + label + ']' if label else '')
            if maximum < (27, 0, 0):
                for symbol in sorted(imports):
                    bad.append('%s: imports %s, introduced in macOS 27.0' % (where, symbol))
            if not found:
                bad.append('%s: no macOS minimum-version load command' % where)
                continue
            need = max(v for _k, v in found)
            if need > maximum:
                bad.append('%s: needs macOS %s, allowed %s' % (where, show(need), show(maximum)))
    for line in bad:
        print('FAIL ' + line, file=out)
    if count == 0:
        print('FAIL no Mach-O files found in: ' + ', '.join(paths), file=out)
        return 1
    print('%s: %d Mach-O slice(s) checked, %d problem(s), maximum minimum %s'
          % ('FAIL' if bad else 'OK', count, len(bad), show(maximum)), file=out)
    return 1 if bad else 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=(__doc__ or 'macOS minimum check').split('\n')[0])
    parser.add_argument('--max', type=parse_version, default=parse_version(MACOS_MINIMUM),
                        help='highest macOS minimum allowed (default %s)' % MACOS_MINIMUM)
    parser.add_argument('paths', nargs='+')
    args = parser.parse_args(argv)
    try:
        return check(args.paths, args.max)
    except (OSError, EOFError, tarfile.TarError) as exc:
        print('ERROR ' + str(exc), file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
