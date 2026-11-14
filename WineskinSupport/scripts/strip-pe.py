#!/usr/bin/python
"""strip-pe.py [-n] <file or directory>... -- removes the debug information from Windows (PE) modules in place:
the .debug_* sections and the COFF symbol table, which the loader never maps. Sections that are loaded keep
their contents, addresses and file offsets. With -n nothing is written and only the sizes are printed.
Runs under the system's Python 2.7 as well as Python 3.

A module is left alone if it is not a PE file, has no debug sections, or has a layout this script does not
handle (debug sections that are not the last data in the file, or loaded sections after them); the reason is
printed.
"""
import os, struct, sys

def align(value, alignment):
    return (value + alignment - 1) // alignment * alignment

def strip(path, dry_run):
    with open(path, 'rb') as f:
        data = bytearray(f.read())
    if len(data) < 0x40 or data[:2] != b'MZ':
        return None
    pe = struct.unpack_from('<I', data, 0x3c)[0]
    if pe + 24 > len(data) or data[pe:pe + 4] != b'PE\0\0':
        return None
    section_count = struct.unpack_from('<H', data, pe + 6)[0]
    symbol_table, symbol_count = struct.unpack_from('<II', data, pe + 12)
    optional_size = struct.unpack_from('<H', data, pe + 20)[0]
    optional = pe + 24
    magic = struct.unpack_from('<H', data, optional)[0]
    if magic not in (0x10b, 0x20b):
        return None
    section_alignment, file_alignment = struct.unpack_from('<II', data, optional + 32)
    table = optional + optional_size
    strings = symbol_table + symbol_count * 18 if symbol_table else 0

    def section_name(raw):
        raw = raw.rstrip(b'\0')
        if raw.startswith(b'/') and strings:
            offset = strings + int(bytes(raw[1:]).decode('ascii'))
            return bytes(data[offset:data.index(b'\0', offset)])
        return bytes(raw)

    sections = []
    for i in range(section_count):
        entry = table + i * 40
        name = section_name(data[entry:entry + 8])
        virtual_size, virtual_address, raw_size, raw_pointer = struct.unpack_from('<IIII', data, entry + 8)
        sections.append((name, virtual_size, virtual_address, raw_size, raw_pointer, bytes(data[entry:entry + 40])))

    is_debug = [s[0].startswith(b'.debug') or s[0] == b'.gnu_debuglink' for s in sections]
    if not any(is_debug):
        if not symbol_table:
            return None
        first_debug = section_count
    else:
        first_debug = is_debug.index(True)
        if not all(is_debug[first_debug:]):
            return 'a loaded section follows the debug sections'
    kept = sections[:first_debug]
    if not kept:
        return 'no section is left'
    end_of_kept = max([s[4] + s[3] for s in kept if s[3]] or [0])
    for s in sections[first_debug:]:
        if s[3] and s[4] < end_of_kept:
            return 'a debug section lies before loaded data'
    if symbol_table and symbol_table < end_of_kept:
        return 'the symbol table lies before loaded data'

    # Sections whose names are longer than eight characters keep them in a string table of their own.
    new_strings = bytearray(b'\0\0\0\0')
    new_entries = []
    for name, virtual_size, virtual_address, raw_size, raw_pointer, entry in kept:
        entry = bytearray(entry)
        if len(name) > 8:
            entry[0:8] = ('/%d' % len(new_strings)).encode('ascii').ljust(8, b'\0')
            new_strings += name + b'\0'
        new_entries.append(bytes(entry))
    struct.pack_into('<I', new_strings, 0, len(new_strings))

    new_end = align(end_of_kept, file_alignment)
    out = bytearray(data[:new_end].ljust(new_end, b'\0'))
    for i, entry in enumerate(new_entries):
        out[table + i * 40:table + (i + 1) * 40] = entry
    for i in range(len(new_entries), section_count):
        out[table + i * 40:table + (i + 1) * 40] = b'\0' * 40
    struct.pack_into('<H', out, pe + 6, len(new_entries))
    if len(new_strings) > 4:
        struct.pack_into('<II', out, pe + 12, new_end, 0)
        out += new_strings
    else:
        struct.pack_into('<II', out, pe + 12, 0, 0)
    last = max(kept, key=lambda s: s[2])
    struct.pack_into('<I', out, optional + 56, align(last[2] + max(last[1], 1), section_alignment))  # SizeOfImage
    struct.pack_into('<I', out, optional + 64, 0)                                                   # CheckSum

    if len(out) >= len(data):
        return None
    if not dry_run:
        mode = os.stat(path).st_mode
        temporary = path + '.strip-pe'
        with open(temporary, 'wb') as f:
            f.write(out)
        os.chmod(temporary, mode)
        os.rename(temporary, path)
    return len(data), len(out)

def main():
    arguments = sys.argv[1:]
    dry_run = arguments[:1] == ['-n']
    if dry_run:
        arguments = arguments[1:]
    before = after = count = 0
    for argument in arguments:
        if os.path.isdir(argument):
            paths = [os.path.join(root, name) for root, _, names in os.walk(argument) for name in names]
        else:
            paths = [argument]
        for path in sorted(paths):
            if os.path.islink(path) or not os.path.isfile(path):
                continue
            result = strip(path, dry_run)
            if isinstance(result, str):
                print('%s: left alone: %s' % (path, result))
            elif result:
                before += result[0]; after += result[1]; count += 1
    print('%d modules: %.1f MB -> %.1f MB' % (count, before / 1e6, after / 1e6))

if __name__ == '__main__':
    main()
