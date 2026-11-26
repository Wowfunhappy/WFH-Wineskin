#!/usr/bin/env python
"""Inventory valid embedded DXBC containers; does not inspect compressed packs.

Works with the system Python 2.7 on Mavericks and Python 3. Reports raw SM5.1
descriptor declaration tokens as evidence; this is not a full shader decoder.
"""
from __future__ import print_function
import argparse
import collections
import hashlib
import json
import struct


def u32(data, offset):
    return struct.unpack_from('<I', data, offset)[0]


def containers(data):
    offset = 0
    while True:
        offset = data.find(b'DXBC', offset)
        if offset < 0:
            return
        base = offset
        offset += 4
        if base + 32 > len(data):
            continue
        size, count = struct.unpack_from('<II', data, base + 24)
        if size < 32 or base + size > len(data) or not 0 < count <= (size - 32) // 4:
            continue
        chunks = []
        for i in range(count):
            chunk = u32(data, base + 32 + i * 4)
            if chunk < 32 + count * 4 or chunk + 8 > size:
                break
            length = u32(data, base + chunk + 4)
            if chunk + 8 + length > size:
                break
            chunks.append((data[base + chunk:base + chunk + 4],
                           data[base + chunk + 8:base + chunk + 8 + length]))
        else:
            yield base, chunks


def inspect(path):
    with open(path, 'rb') as stream:
        data = stream.read()
    versions = collections.Counter()
    declarations = collections.Counter()
    shaders = []
    errors = []
    container_count = 0
    for offset, chunks in containers(data):
        container_count += 1
        for tag, code in chunks:
            if tag not in (b'SHDR', b'SHEX'):
                continue
            if len(code) < 8 or len(code) % 4:
                errors.append('Invalid shader size at %#x' % offset)
                continue
            tokens = struct.unpack('<%dI' % (len(code) // 4), code)
            if tokens[1] != len(tokens):
                errors.append('Invalid shader token count at %#x' % offset)
                continue
            kind, major, minor = tokens[0] >> 16, (tokens[0] >> 4) & 15, tokens[0] & 15
            stage = {0: 'pixel', 1: 'vertex', 2: 'geometry', 3: 'hull',
                     4: 'domain', 5: 'compute'}.get(kind, 'unknown-%d' % kind)
            version = '%s_%d_%d' % (stage, major, minor)
            versions[version] += 1
            shaders.append({'container_offset': offset, 'version': version,
                            'sha256': hashlib.sha256(code).hexdigest()})
            cursor = 2
            while cursor < len(tokens):
                opcode = tokens[cursor] & 0x7ff
                length = (tokens[cursor] >> 24) & 0x7f
                # Custom data records use a separate length word.
                if opcode == 0x35 and cursor + 1 < len(tokens):
                    length = tokens[cursor + 1]
                if not length or cursor + length > len(tokens):
                    errors.append('Invalid instruction length at %#x token %d' % (offset, cursor))
                    break
                if major == 5 and minor == 1 and opcode in (0x58, 0x59, 0x5a):
                    declarations[tuple(tokens[cursor:cursor + length])] += 1
                cursor += length
    return {'path': path, 'file_sha256': hashlib.sha256(data).hexdigest(),
            'scope': 'Embedded DXBC only; compressed archives and runtime shaders not inspected',
            'container_count': container_count, 'shader_versions': dict(versions),
            'shaders': shaders, 'errors': errors,
            'sm51_descriptor_declarations': [
                {'count': count, 'tokens': ['0x%08x' % v for v in tokens]}
                for tokens, count in sorted(declarations.items())]}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable')
    args = parser.parse_args()
    print(json.dumps(inspect(args.executable), indent=2, sort_keys=True))
