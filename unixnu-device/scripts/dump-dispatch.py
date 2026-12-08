#!/usr/bin/env python3
"""dump-dispatch.py KERNEL SYMBOL COUNT

Print a user client's external method table: selector, handler, argument checks.

The selector numbering of an Apple user client is the protocol a userspace
framework speaks to it, and it is written down nowhere outside the table
itself. Every entry is an `IOExternalMethodDispatch`: a signed function
pointer, then the counts the dispatcher enforces before the handler is
reached -- scalars in, bytes in, scalars out, bytes out. A handler whose
checks say "536 bytes out" cannot be answered with a status alone.

Pointers in the table are arm64e signed, with the target's offset from the
image base in the low thirty-two bits; `0xffffffff` in a count field means the
handler takes a variable amount.

Run it against kernel/kernel.macho, which has every kext prelinked into it.
"""
import struct, subprocess, sys
from pathlib import Path

def commands(data, at):
    count = struct.unpack_from('<I', data, at + 16)[0]
    where = at + 32
    for _ in range(count):
        kind, size = struct.unpack_from('<II', data, where)
        yield kind & 0x7FFFFFFF, where, size
        where += size

def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    data = Path(sys.argv[1]).read_bytes()
    wanted, entries = sys.argv[2], int(sys.argv[3])
    if not wanted.startswith('__'):
        wanted = '_' + wanted

    places = [struct.unpack_from('<QQQQ', data, off + 24)
              for kind, off, _ in commands(data, 0) if kind == 0x19]
    base = min(start for start, _, _, _ in places if start)

    def file_offset(address):
        for start, length, at, _ in places:
            if start <= address < start + length:
                return at + (address - start)
        return None

    byaddr, byname = {}, {}
    roots = [0] + [struct.unpack_from('<QQI', data, off + 8)[1]
                   for kind, off, _ in commands(data, 0) if kind == 0x35]
    for at in roots:
        for kind, off, _ in commands(data, at):
            if kind == 0x2:
                symbols, count, strings, _ = struct.unpack_from('<IIII', data, off + 8)
                for i in range(count):
                    name_at, _, _, _, value = struct.unpack_from('<IBBHQ', data, symbols + i * 16)
                    s = strings + name_at
                    name = data[s:data.index(b'\0', s)].decode(errors='replace')
                    byaddr.setdefault(value, name)
                    byname.setdefault(name, value)

    if wanted not in byname:
        sys.exit("no symbol " + wanted)
    off = file_offset(byname[wanted])
    print("%s at %#x" % (wanted, byname[wanted]))

    rows = []
    for i in range(entries):
        ptr, si, ss, so, sos = struct.unpack_from('<QIIII', data, off + i * 24)
        rows.append((i, byaddr.get(base + (ptr & 0xFFFFFFFF)), si, ss, so, sos))

    raw = [r[1] for r in rows if r[1]]
    pretty = dict(zip(raw, subprocess.run(['c++filt'] + raw,
                                          capture_output=True, text=True).stdout.splitlines()))
    show = lambda n: 'var' if n == 0xFFFFFFFF else str(n)
    for i, name, si, ss, so, sos in rows:
        who = (pretty.get(name, name) or '?').split('(')[0]
        who = who.split('::')[-1] if '::' in who else who
        print("  %3d  %-34s in %4s scalars %6s bytes, out %3s scalars %6s bytes"
              % (i, who, show(si), show(ss), show(so), show(sos)))

main()
