#!/usr/bin/env python3
"""vtable-slots.py KERNEL VTABLE_ADDRESS [COUNT] -- name what a vtable's slots point at.

This answers the question the rest of this directory could not: given a vtable
address, which method is in which slot. Several wrong turns in the display work
came from guessing that -- patching a slot because a call site used its offset,
without ever checking what Apple had put there.

The entries are not pointers. This collection is built with chained fixups
(LC_DYLD_CHAINED_FIXUPS), so each qword is a `dyld_chained_ptr_arm64e_auth_rebase`:

    bits  0-31   target, as an offset from the image base
    bits 32-47   the PAC diversity constant
    bit     48   addrDiv
    bits 49-50   the key
    bits 51-61   the offset to the next fixup
    bit     62   bind
    bit     63   auth

So the target is `image base + (raw & 0xffffffff)`, and the diversity -- which
`emit-class-addresses.py` already reads for re-signing -- is bits 32-47. The
image base is the lowest segment vmaddr, 0xfffffff007004000 for this kernel.

Verified against known ground truth: slots 0, 1 and 2 of any OSObject subclass
come out as its D1 destructor, its D0 destructor and OSObject::release.

Offsets are printed **from the vptr**, because that is what call sites use. An
object's vptr points at the first virtual slot -- `vtable + 0x10` -- so
`ldr x9, [x16, #0x888]` is slot `0x888 / 8`. Measuring from the vtable symbol
instead is off by two slots.
"""
import bisect
import struct
import sys
from pathlib import Path


def commands(data, at):
    count = struct.unpack_from('<I', data, at + 16)[0]
    where = at + 32
    for _ in range(count):
        kind, size = struct.unpack_from('<II', data, where)
        yield kind & 0x7FFFFFFF, where, size
        where += size


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    data = Path(sys.argv[1]).read_bytes()
    vtable = int(sys.argv[2], 0)
    count = int(sys.argv[3], 0) if len(sys.argv) > 3 else 64

    places = [struct.unpack_from('<QQQQ', data, off + 24)
              for kind, off, _ in commands(data, 0) if kind == 0x19]
    base = min(start for start, _, _, _ in places if start)

    def file_offset(address):
        for start, length, at, _ in places:
            if at and start <= address < start + length:
                return at + (address - start)
        return None

    symbols = []
    roots = [0] + [struct.unpack_from('<QQI', data, off + 8)[1]
                   for kind, off, _ in commands(data, 0) if kind == 0x35]
    for at in roots:
        for kind, off, _ in commands(data, at):
            if kind == 0x2:
                table, many, strings, _ = struct.unpack_from('<IIII', data, off + 8)
                for index in range(many):
                    name_at, _, _, _, value = struct.unpack_from(
                        '<IBBHQ', data, table + index * 16)
                    start = strings + name_at
                    if value:
                        symbols.append(
                            (value, data[start:data.index(b'\0', start)].decode(
                                errors='replace')))
    symbols.sort()
    addresses = [address for address, _ in symbols]

    def named(target):
        index = bisect.bisect_right(addresses, target) - 1
        if index < 0:
            return '?'
        address, name = symbols[index]
        return name if target == address else '%s+%#x' % (name, target - address)

    print('vtable %#x, image base %#x' % (vtable, base))
    first = file_offset(vtable) + 16
    for slot in range(count):
        raw = int.from_bytes(data[first + slot * 8:first + slot * 8 + 8], 'little')
        if not (raw >> 63) & 1:
            print('  slot %4d  %016x  not an auth-rebase' % (slot, raw))
            continue
        target = base + (raw & 0xFFFFFFFF)
        # The offset printed is **from the vptr**, which is what a call site
        # uses: an object's vptr points at the first virtual slot, i.e. at
        # `vtable + 0x10`, so a site that does `ldr x9, [x16, #0x888]` wants
        # slot 0x888/8. Printing the offset from the vtable *symbol* instead
        # is off by two slots and invites exactly the mistake this tool exists
        # to prevent.
        print('  slot %4d  vptr+%#06x  div %#06x  %s'
              % (slot, slot * 8, (raw >> 32) & 0xFFFF, named(target)))


main()
