#!/usr/bin/env python3
"""emit-iomfb-addresses.py KERNEL OUT.h

Run it against the kernel this board builds -- kernel/kernel.macho -- not
against the installer's kernelcache. The two hold the same code, but the
prelinker rebases every kext into this kernel's address space on the way in,
and only the rebased addresses are the ones that exist at run time. They
differ in the top twenty-four bits alone (0xfffffe00... becomes
0xfffffff0...), which is exactly the sort of difference that looks like
nothing and faults on first use.

A build therefore runs twice the first time: once to produce a kernel to read
the addresses out of, then again with them. Apple's kexts sit at the same
places whatever this board's own code does, so the second build settles it.


Write down where the display class is, so the driver need not name it.

A subclass of IOMobileFramebufferLegacy cannot be linked on this board: the
parent is in a kext and everything here goes into the kernel binary, which is
linked before any kext exists. What it can do is build the object itself at
run time -- the right number of zeroed bytes, with a copy of the family's
vtable and nine entries of its own.

That needs three things out of the collection, and all three are in it:
where the vtable is, how large the class is, and the signing discriminator
for each slot being replaced. All three are in the kernelcache; the last is in
the vtable entries themselves, which are signed pointers and carry what they
are signed with.

Everything is written unslid. The slide is one subtraction at run time.
"""
import re
import struct
import sys
from pathlib import Path

FAMILY = 'com.apple.iokit.IOMobileGraphicsFamily'
NINE = ['set_notify_tag_mask_gated', 'supported_frame_info', 'factory_portal',
        'executeFactoryConfigurations_gated', 'set_frame_info_notification_state_gated',
        'do_swap_info_notify_gated', 'notify_swap_done_gated', 'notify_crc_ready_gated',
        'are_timings_enabled']
SLOT = dict(zip(NINE, [318, 320, 361, 362, 428, 429, 462, 463, 470]))


def commands(data, at):
    count = struct.unpack_from('<I', data, at + 16)[0]
    where = at + 32
    for _ in range(count):
        kind, size = struct.unpack_from('<II', data, where)
        yield kind & 0x7FFFFFFF, where, size
        where += size


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    data = Path(sys.argv[1]).read_bytes()

    places = [struct.unpack_from('<QQQQ', data, off + 24)
              for kind, off, _ in commands(data, 0) if kind == 0x19]

    def file_offset(address):
        for start, length, at, _ in places:
            if start <= address < start + length:
                return at + (address - start)
        return None

    entries = {}
    for kind, off, _ in commands(data, 0):
        if kind == 0x35:
            address, where, name_at = struct.unpack_from('<QQI', data, off + 8)
            start = off + name_at
            entries[data[start:data.index(b'\0', start)].decode()] = where
    at = entries[FAMILY]

    table = {}
    for kind, off, _ in commands(data, at):
        if kind == 0x2:
            symbols, count, strings, _ = struct.unpack_from('<IIII', data, off + 8)
            for index in range(count):
                name_at, _, _, _, value = struct.unpack_from('<IBBHQ', data, symbols + index * 16)
                start = strings + name_at
                table[data[start:data.index(b'\0', start)].decode(errors='replace')] = value

    vtable = table['__ZTV25IOMobileFramebufferLegacy']
    metaclass = table['__ZN25IOMobileFramebufferLegacy10gMetaClassE']

    size = None
    code = file_offset(table['__ZN25IOMobileFramebufferLegacy9MetaClassC2Ev'])
    for step in range(0, 0x80, 4):
        word = int.from_bytes(data[code + step:code + step + 4], 'little')
        if (word & 0x7F800000) == 0x52800000:
            size = (word >> 5) & 0xFFFF
            break

    slots = 0
    base = file_offset(vtable) + 16
    while slots < 4096 and int.from_bytes(data[base + slots * 8:base + slots * 8 + 8], 'little'):
        slots += 1

    # The signing diversity of each entry, read from this collection rather
    # than from the header.
    #
    # The header carries them too, and for five of the nine it agrees. For the
    # other four it does not -- 318, 320, 361 and 362 are 0xd5cf, 0x7dc3,
    # 0xf329 and 0xcd03 here against 0xb486, 0xbd70, 0x358b and 0xe1af there --
    # and a pointer signed with the wrong one is a fault the first time it is
    # called. The collection this board runs is the only authority on it.
    #
    # Each entry is a chained fixup: bit 63 says it is signed, bits 49 and 50
    # carry the key and whether the address is blended in, and bits 32 to 47
    # are the diversity. Every slot here is key IA with no address blending,
    # so signing one is pacia with the diversity as the modifier.
    diversity = {}
    for name, slot in SLOT.items():
        raw = int.from_bytes(data[base + slot * 8:base + slot * 8 + 8], 'little')
        if not (raw >> 63) & 1:
            sys.exit('slot %d is not a signed pointer' % slot)
        if ((raw >> 49) & 3) != 0:
            sys.exit('slot %d is not signed with the instruction key' % slot)
        diversity[name] = (raw >> 32) & 0xFFFF

    # And how the object's own vtable pointer is signed, which its constructor
    # says: x17 = this, movk #disc lsl 48 (that is a blend of the address with
    # a constant), then pacda of the vtable's first entry. Key DA,
    # address-blended, constant below.
    ctor = file_offset(table['__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass'])
    blend = None
    for step in range(0, 0x60, 4):
        word = int.from_bytes(data[ctor + step:ctor + step + 4], 'little')
        if (word & 0xFF800000) == 0xF2800000 and ((word >> 21) & 3) == 3:
            blend = (word >> 5) & 0xFFFF
        if (word & 0xFFFFFC00) == 0xDAC10800 and blend is not None:
            break
    if blend is None:
        sys.exit('the constructor does not sign its vtable pointer the expected way')

    out = ['// Generated by scripts/emit-iomfb-addresses.py. Do not edit.',
           '// Addresses are the collection\'s own, before any slide.',
           '#pragma once', '#include <stdint.h>', '',
           'static const uint64_t kIOMFBLegacyVtable   = 0x%xULL;' % vtable,
           'static const uint64_t kIOMFBLegacyMetaClass = 0x%xULL;' % metaclass,
           'static const uint32_t kIOMFBLegacyBytes    = %d;' % size,
           'static const uint32_t kIOMFBLegacySlots    = %d;' % slots,
           '// The object\'s vtable pointer: pacda(vtable + 0x10, blend(this, this value)).',
           'static const uint16_t kIOMFBLegacyVptrBlend = 0x%04x;' % blend, '',
           'struct StallionIOMFBSlot { uint32_t slot; uint16_t diversity; const char *name; };',
           'static const struct StallionIOMFBSlot kIOMFBLegacyPure[] = {']
    for name in NINE:
        out.append('\t{ %3d, 0x%04x, "%s" },' % (SLOT[name], diversity[name], name))
    out.append('};')
    out.append('')
    # And the diversity of every slot, because the table cannot simply be
    # copied: bit 48 of each entry says the address is blended into the
    # signature, and it is set on all of them. An entry therefore means what
    # it means only where it sits, so every one has to be authenticated
    # against its old place and signed again for its new one.
    out.append('// Each slot: signed pacia(target, blend(address of the slot, this)).')
    out.append('static const uint16_t kIOMFBLegacyDiversity[%d] = {' % slots)
    row = []
    for index in range(slots):
        raw = int.from_bytes(data[base + index * 8:base + index * 8 + 8], 'little')
        if not (raw >> 63) & 1 or not (raw >> 48) & 1 or ((raw >> 49) & 3) != 0:
            sys.exit('slot %d is not signed like the others' % index)
        row.append('0x%04x,' % ((raw >> 32) & 0xFFFF))
        if len(row) == 8:
            out.append('\t' + ' '.join(row)); row = []
    if row:
        out.append('\t' + ' '.join(row))
    out.append('};')
    out.append('')
    Path(sys.argv[2]).write_text('\n'.join(out) + '\n')
    print('\n'.join(out[4:]))


main()
