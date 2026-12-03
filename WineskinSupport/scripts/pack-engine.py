#!/usr/bin/python
"""pack-engine.py [-u] <Engine directory or file>... -- stores the engine's Windows modules
(lib/wine/*-windows), .NET runtime (share/wine/mono) and locale data (share/wine/nls) compressed, each file in
place under its own name: a 96-byte header (the magic, the size of the contents, their SHA-256, the SHA-256
of the dictionary) and the contents as a Zstandard frame. ntdll reads such a file from the store of unpacked
contents that all wrappers share (dlls/ntdll/unix/file.c, "packed files").

The engine's Mac libraries (the .dylib files in lib and lib/gstreamer-1.0) are packed the same way, without a
dictionary: dyld can't read a packed file, so a wrapper's launcher unpacks them into a folder of
~/Library/Caches/Wineskin/Libraries before Wine starts (UnpackedLibraries() in wrapper/src/main.m).

The files of one of those directories have much in common, so each directory gets a dictionary, trained on
its files, that they are compressed against. A dictionary is a packed file too (one without a dictionary):
lib/wine/dictionaries/<its hash>.

A file keeps its modification time; a file that is packed already, or that would not get smaller, is left
alone. -u unpacks instead. A file argument is packed with the dictionary the packed files beside it name
(or unpacked), for a module that replaces one in a packed engine. An engine packed by an earlier version of
this script (zlib, "packed file 1") is unpacked first.

A Windows module is packed with its link time (the COFF header's TimeDateStamp) replaced by a hash of its
contents, so that a module built twice from the same source has the same contents, and the same entry in the
store, and one that differs has another link time: wined3d starts its shader cache anew by it
(dlls/wined3d/shader_precompile.h).

Needs the zstd program that deps/build_deps.sh builds (deps/build/bin/zstd, or $WS_ZSTD). Runs under the
system's Python 2.7 as well as Python 3.
"""
import hashlib, os, shutil, struct, subprocess, sys, tempfile, zlib

MAGIC_1 = b'Wineskin packed file 1\n'.ljust(24, b'\0')
MAGIC = b'Wineskin packed file 2\n'.ljust(24, b'\0')
HEADER = 96
NO_DICTIONARY = b'\0' * 32
ZSTD = os.environ.get('WS_ZSTD') or os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                 '..', 'deps', 'build', 'bin', 'zstd')
LEVEL = ['-19', '--zstd=wlog=25']
# The largest dictionary of a directory, by the directory's name.
DICTIONARY_SIZE = {'mono': 8000000, 'nls': 1000000}
DEFAULT_DICTIONARY_SIZE = 8000000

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

def mac_libraries(engine):
    result = []
    for directory in (os.path.join(engine, 'lib'), os.path.join(engine, 'lib', 'gstreamer-1.0')):
        if os.path.isdir(directory):
            for name in sorted(os.listdir(directory)):
                path = os.path.join(directory, name)
                if name.endswith(('.dylib', '.so')) and os.path.isfile(path) and not os.path.islink(path):
                    result.append(path)
    return result

def files_of(directory):
    result = []
    for root, _, names in os.walk(directory):
        for name in sorted(names):
            path = os.path.join(root, name)
            if os.path.isfile(path) and not os.path.islink(path) and name not in PLAIN:
                result.append(path)
    return sorted(result)

def read(path):
    with open(path, 'rb') as f:
        return f.read()

def replace(path, data):
    status = os.stat(path)
    temporary = path + '.pack-engine'
    with open(temporary, 'wb') as f:
        f.write(data)
    os.chmod(temporary, status.st_mode & 0o7777)
    os.utime(temporary, (status.st_atime, status.st_mtime))
    os.rename(temporary, path)

def with_contents_as_link_time(data):
    if len(data) < 0x40 or data[:2] != b'MZ':
        return data
    pe = struct.unpack_from('<I', data, 0x3c)[0]
    if pe + 12 > len(data) or data[pe:pe + 4] != b'PE\0\0':
        return data
    data = data[:pe + 8] + b'\0\0\0\0' + data[pe + 12:]
    return data[:pe + 8] + hashlib.sha256(data).digest()[:4] + data[pe + 12:]

def zstd(arguments, data):
    """Runs zstd on the data, through files: it reads and writes large inputs at its own pace."""
    work = tempfile.mkdtemp()
    try:
        source = os.path.join(work, 'in')
        target = os.path.join(work, 'out')
        with open(source, 'wb') as f:
            f.write(data)
        subprocess.check_call([ZSTD, '-q', '-f'] + [a for a in arguments if a != '-c'] + ['-o', target, source])
        return read(target)
    finally:
        shutil.rmtree(work, True)

def dictionaries_dir(path):
    """lib/wine/dictionaries of the engine that holds "path"."""
    directory = os.path.dirname(os.path.abspath(path))
    while directory != '/':
        candidate = os.path.join(directory, 'lib', 'wine')
        if os.path.isdir(candidate):
            return os.path.join(candidate, 'dictionaries')
        directory = os.path.dirname(directory)
    return None

dictionary_files = {}

def dictionary_file(path, dictionary):
    """A plain copy of the dictionary a packed file names, for zstd to read; one for a run."""
    if dictionary not in dictionary_files:
        name = os.path.join(dictionaries_dir(path), ''.join('%02x' % b for b in bytearray(dictionary)))
        temporary = tempfile.NamedTemporaryFile(delete=False)
        temporary.write(contents(name))
        temporary.close()
        dictionary_files[dictionary] = temporary.name
    return dictionary_files[dictionary]

def remove_dictionary_files():
    for name in dictionary_files.values():
        os.unlink(name)
    dictionary_files.clear()

def contents(path, data=None):
    """The contents of a file, packed or not."""
    if data is None:
        data = read(path)
    if data[:24] == MAGIC_1:
        return zlib.decompress(data[64:])
    if data[:24] != MAGIC:
        return data
    size = struct.unpack('<Q', data[24:32])[0]
    dictionary = data[64:96]
    arguments = ['-d', '-c', '--memory=64MB']
    if dictionary != NO_DICTIONARY:
        arguments += ['-D', dictionary_file(path, dictionary)]
    out = zstd(arguments, data[HEADER:])
    if len(out) != size or hashlib.sha256(out).digest() != data[32:64]:
        raise RuntimeError('%s is damaged' % path)
    return out

def packed(data, compressed, dictionary):
    return MAGIC + struct.pack('<Q', len(data)) + hashlib.sha256(data).digest() + dictionary + compressed

def write_dictionary(directory, data):
    """Stores a dictionary as a packed file of the engine's and returns its hash."""
    digest = hashlib.sha256(data).digest()
    if not os.path.isdir(directory):
        os.makedirs(directory)
    path = os.path.join(directory, hashlib.sha256(data).hexdigest())
    with open(path, 'wb') as f:
        f.write(packed(data, zstd(LEVEL + ['-c'], data), NO_DICTIONARY))
    return digest

def pack_directory(directory, work):
    """Packs the plain files of one directory against a dictionary trained on them."""
    plain = {}
    for path in files_of(directory):
        data = read(path)
        if data[:24] == MAGIC_1:
            data = contents(path, data)
        elif data[:24] == MAGIC:
            continue
        if data:
            plain[path] = with_contents_as_link_time(data)
    if not plain:
        return 0, 0, 0
    # zstd works on files: the contents under numbered names, in the order of the paths
    source = os.path.join(work, 'plain')
    target = os.path.join(work, 'packed')
    for d in (source, target):
        shutil.rmtree(d, True)
        os.makedirs(d)
    paths = sorted(plain)
    names = []
    for i, path in enumerate(paths):
        name = os.path.join(source, '%06d' % i)
        with open(name, 'wb') as f:
            f.write(plain[path])
        names.append(name)
    dictionary = NO_DICTIONARY
    arguments = list(LEVEL)
    if len(paths) >= 16:
        trained = os.path.join(work, 'dictionary')
        size = DICTIONARY_SIZE.get(os.path.basename(directory), DEFAULT_DICTIONARY_SIZE)
        if os.path.exists(trained):
            os.unlink(trained)
        subprocess.call([ZSTD, '-q', '--train-fastcover=k=1024,d=8,steps=4', '--maxdict=%d' % size, '-B262144',
                         '-o', trained] + names, stderr=open(os.devnull, 'w'))
        if os.path.exists(trained) and os.path.getsize(trained):
            dictionary = write_dictionary(dictionaries_dir(directory), read(trained))
            arguments += ['-D', trained]
    for i in range(0, len(names), 500):
        subprocess.check_call([ZSTD, '-q', '-f'] + arguments + ['--output-dir-flat', target] + names[i:i + 500])
    before = after = count = 0
    for i, path in enumerate(paths):
        data = plain[path]
        new = packed(data, read(os.path.join(target, '%06d.zst' % i)), dictionary)
        if len(new) >= len(data):
            if read(path) != data:
                replace(path, data)
            continue
        before += len(data); after += len(new); count += 1
        replace(path, new)
    return count, before, after

def pack_file(path):
    """Packs one file with the dictionary of the packed files beside it."""
    data = read(path)
    if data[:24] == MAGIC:
        return 0, 0, 0
    data = with_contents_as_link_time(contents(path, data))
    dictionary = NO_DICTIONARY
    for name in sorted(os.listdir(os.path.dirname(os.path.abspath(path)))):
        other = os.path.join(os.path.dirname(os.path.abspath(path)), name)
        if other != os.path.abspath(path) and os.path.isfile(other):
            with open(other, 'rb') as f:
                header = f.read(HEADER)
            if header[:24] == MAGIC and header[64:96] != NO_DICTIONARY:
                dictionary = header[64:96]
                break
    arguments = LEVEL + ['-c']
    if dictionary != NO_DICTIONARY:
        arguments += ['-D', dictionary_file(path, dictionary)]
    new = packed(data, zstd(arguments, data), dictionary)
    if len(new) >= len(data):
        return 0, 0, 0
    replace(path, new)
    return 1, len(data), len(new)

def pack_mac_library(path):
    """Packs one of the engine's Mac libraries, without a dictionary."""
    data = read(path)
    if data[:24] == MAGIC:
        return 0, 0, 0
    data = contents(path, data)
    new = packed(data, zstd(LEVEL + ['-c'], data), NO_DICTIONARY)
    if len(new) >= len(data):
        return 0, 0, 0
    replace(path, new)
    return 1, len(data), len(new)

def unpack(arguments):
    before = after = count = 0
    for argument in arguments:
        if os.path.isfile(argument):
            paths = [argument]
        else:
            paths = [p for d in packed_dirs(argument) for p in files_of(d)] + mac_libraries(argument)
        for path in paths:
            data = read(path)
            if data[:24] not in (MAGIC, MAGIC_1):
                continue
            new = contents(path, data)
            before += len(data); after += len(new); count += 1
            replace(path, new)
        if os.path.isdir(argument):
            shutil.rmtree(os.path.join(argument, 'lib', 'wine', 'dictionaries'), True)
    return count, before, after

def main():
    arguments = sys.argv[1:]
    if not os.access(ZSTD, os.X_OK):
        sys.exit('no zstd at %s; run deps/build_deps.sh' % ZSTD)
    if '-u' in arguments:
        count, before, after = unpack([a for a in arguments if a != '-u'])
    else:
        count = before = after = 0
        work = tempfile.mkdtemp()
        try:
            for argument in arguments:
                if os.path.isfile(argument):
                    results = [pack_file(argument)]
                else:
                    results = [pack_directory(d, work) for d in packed_dirs(argument)]
                    results += [pack_mac_library(p) for p in mac_libraries(argument)]
                for c, b, a in results:
                    count += c; before += b; after += a
        finally:
            shutil.rmtree(work, True)
    remove_dictionary_files()
    print('%d files: %.1f MB -> %.1f MB' % (count, before / 1e6, after / 1e6))

if __name__ == '__main__':
    main()
