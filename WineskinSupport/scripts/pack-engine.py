#!/usr/bin/python
"""pack-engine.py [-u] [-n] <Engine directory or file>... -- stores the engine's Windows modules
(lib/wine/*-windows), .NET runtime (share/wine/mono) and locale data (share/wine/nls) compressed, each file in place under its own name: a
64-byte header (the magic, the size of the contents, their SHA-256) and the contents as a zlib stream. ntdll
reads such a file from the store of unpacked contents that all wrappers share (dlls/ntdll/unix/file.c, "packed
files"). A file keeps its modification time; a file that is packed already, or that would not get smaller, is
left alone. -u unpacks instead; -n only prints what packing would save. A file argument is packed (or
unpacked) whatever directory it is in. Runs under the system's Python 2.7 as well as Python 3.

A Windows module is packed with its link time (the COFF header's TimeDateStamp) set to zero, so that a
module built twice from the same source has the same contents, and the same entry in the store.
"""
import hashlib, os, struct, sys, zlib

MAGIC = b'Wineskin packed file 1\n'.ljust(24, b'\0')

# wineserver reads this one itself (server/unicode.c).
PLAIN = ('l_intl.nls',)

def packed_dirs(engine):
    wine = os.path.join(engine, 'lib', 'wine')
    if os.path.isdir(wine):
        for name in sorted(os.listdir(wine)):
            if name.endswith('-windows'):
                yield os.path.join(wine, name)
    for name in ('mono', 'nls'):
        directory = os.path.join(engine, 'share', 'wine', name)
        if os.path.isdir(directory):
            yield directory

def files(arguments):
    for argument in arguments:
        if os.path.isfile(argument):
            yield argument
            continue
        for directory in packed_dirs(argument):
            for root, _, names in os.walk(directory):
                for name in sorted(names):
                    path = os.path.join(root, name)
                    if os.path.isfile(path) and not os.path.islink(path) and name not in PLAIN:
                        yield path

def without_link_time(data):
    if len(data) < 0x40 or data[:2] != b'MZ':
        return data
    pe = struct.unpack_from('<I', data, 0x3c)[0]
    if pe + 12 > len(data) or data[pe:pe + 4] != b'PE\0\0':
        return data
    return data[:pe + 8] + b'\0\0\0\0' + data[pe + 12:]

def replace(path, data):
    status = os.stat(path)
    temporary = path + '.pack-engine'
    with open(temporary, 'wb') as f:
        f.write(data)
    os.chmod(temporary, status.st_mode & 0o7777)
    os.utime(temporary, (status.st_atime, status.st_mtime))
    os.rename(temporary, path)

def main():
    arguments = sys.argv[1:]
    unpack = '-u' in arguments
    dry_run = '-n' in arguments
    arguments = [a for a in arguments if a not in ('-u', '-n')]
    before = after = count = 0
    for path in files(arguments):
        with open(path, 'rb') as f:
            data = f.read()
        is_packed = data[:24] == MAGIC
        if unpack:
            if not is_packed:
                continue
            contents = zlib.decompress(data[64:])
            if len(contents) != struct.unpack('<Q', data[24:32])[0] or hashlib.sha256(contents).digest() != data[32:64]:
                print('%s: damaged, left alone' % path)
                continue
            new = contents
        else:
            if is_packed:
                continue
            data = without_link_time(data)
            new = MAGIC + struct.pack('<Q', len(data)) + hashlib.sha256(data).digest() + zlib.compress(data, 9)
            if len(new) >= len(data):
                continue
        before += len(data); after += len(new); count += 1
        if not dry_run:
            replace(path, new)
    print('%d files: %.1f MB -> %.1f MB' % (count, before / 1e6, after / 1e6))

if __name__ == '__main__':
    main()
