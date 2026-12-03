#!/usr/bin/env python3
"""derive-iomfb-abi.py KERNELCACHE [--json FILE]

What IOMobileGraphicsFamily looks like in a particular kernelcache.

The display driver this project needs is written against byte offsets into
IOMobileFramebufferLegacy, and those offsets belong to one build of macOS.
The Snapdragon port pins its own to 26.5, build 25F71. Nothing about them
carries to another build, and the way to find out what they are here is to
read them out of the collection this board actually boots.

Reports the two class sizes, the number of virtual slots, and the family's
own identity, so that a number in the driver can be checked against the
kernelcache it has to run in rather than against a comment.
"""
import json
import struct
import sys
from pathlib import Path

FAMILY = 'com.apple.iokit.IOMobileGraphicsFamily'


def load_commands(data, at):
    count = struct.unpack_from('<I', data, at + 16)[0]
    offset = at + 32
    for _ in range(count):
        command, size = struct.unpack_from('<II', data, offset)
        yield command & 0x7FFFFFFF, offset, size
        offset += size


def segments(data):
    out = []
    for command, offset, _ in load_commands(data, 0):
        if command == 0x19:
            out.append(struct.unpack_from('<QQQQ', data, offset + 24))
    return out


def fileset(data):
    out = {}
    for command, offset, _ in load_commands(data, 0):
        if command == 0x35:
            address, where, name_at = struct.unpack_from('<QQI', data, offset + 8)
            start = offset + name_at
            out[data[start:data.index(b'\0', start)].decode()] = (address, where)
    return out


def symbols(data, at):
    for command, offset, _ in load_commands(data, at):
        if command == 0x2:
            table, count, strings, _ = struct.unpack_from('<IIII', data, offset + 8)
            out = {}
            for index in range(count):
                name_at, _, _, _, value = struct.unpack_from('<IBBHQ', data, table + index * 16)
                start = strings + name_at
                out[data[start:data.index(b'\0', start)].decode(errors='replace')] = value
            return out
    return {}


def uuid_of(data, at):
    for command, offset, _ in load_commands(data, at):
        if command == 0x1B:
            raw = data[offset + 8:offset + 24].hex().upper()
            return '-'.join((raw[:8], raw[8:12], raw[12:16], raw[16:20], raw[20:]))
    return None


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    data = Path(sys.argv[1]).read_bytes()
    places = segments(data)

    def where(address):
        for start, length, at, _ in places:
            if start <= address < start + length:
                return at + (address - start)
        return None

    entries = fileset(data)
    if FAMILY not in entries:
        sys.exit('%s is not in this kernelcache' % FAMILY)
    _, at = entries[FAMILY]
    table = symbols(data, at)

    report = {'family': FAMILY, 'uuid': uuid_of(data, at), 'classes': {}}

    # A metaclass constructor passes the instance size to OSMetaClass in w3,
    # as the one immediate it loads; the first such load is that size.
    for mangled, name in (('19IOMobileFramebuffer', 'IOMobileFramebuffer'),
                          ('25IOMobileFramebufferLegacy', 'IOMobileFramebufferLegacy')):
        address = table.get('__ZN%s9MetaClassC2Ev' % mangled)
        if address is None:
            continue
        at_code = where(address)
        for step in range(0, 0x80, 4):
            word = int.from_bytes(data[at_code + step:at_code + step + 4], 'little')
            if (word & 0x7F800000) == 0x52800000:        # movz w_, #imm16
                report['classes'][name] = {'bytes': (word >> 5) & 0xFFFF}
                break

    # And how many virtual slots it has: the vtable runs until its first
    # empty entry, after the two words every one of them begins with.
    address = table.get('__ZTV25IOMobileFramebufferLegacy')
    if address is not None:
        at_table = where(address) + 16
        slots = 0
        while slots < 4096:
            if int.from_bytes(data[at_table + slots * 8:at_table + slots * 8 + 8], 'little') == 0:
                break
            slots += 1
        report['classes'].setdefault('IOMobileFramebufferLegacy', {})['slots'] = slots

    text = json.dumps(report, indent=2, sort_keys=True)
    print(text)
    if '--json' in sys.argv:
        Path(sys.argv[sys.argv.index('--json') + 1]).write_text(text + '\n')


main()
