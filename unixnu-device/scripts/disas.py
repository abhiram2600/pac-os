#!/usr/bin/env python3
"""disas.py KERNEL SYMBOL [BYTES] -- disassemble one function out of the prelinked kernel.

The point is to read what Apple's own handler writes into a structure we have
to fill ourselves. Addresses in branch targets resolve against the kernel's
symbol table where they can.
"""
import struct, sys
from pathlib import Path
from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM

def commands(data, at):
    count = struct.unpack_from('<I', data, at + 16)[0]
    where = at + 32
    for _ in range(count):
        kind, size = struct.unpack_from('<II', data, where)
        yield kind & 0x7FFFFFFF, where, size
        where += size

data = Path(sys.argv[1]).read_bytes()
wanted = sys.argv[2]
if not wanted.startswith('__'):
    wanted = '_' + wanted
length = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x200

places = [struct.unpack_from('<QQQQ', data, off + 24)
          for kind, off, _ in commands(data, 0) if kind == 0x19]

# Which of a segment's addresses are code.
#
# This collection lists the same kernel symbol twice: once with an address in
# __PRELINK_TEXT, which is read-only data at initprot 0x1, and once with the
# real rebased address in __TEXT_EXEC at initprot 0x5. A first-match-wins
# lookup takes the __PRELINK_TEXT one, and disassembling that gives nonsense
# or, as here, no file offset at all. Calling it is worse: a kernel
# instruction fetch abort at exactly the address branched to, which cost three
# boots before it was understood.
executable = [struct.unpack_from('<QQQQ', data, off + 24)
              for kind, off, _ in commands(data, 0)
              if kind == 0x19 and struct.unpack_from('<ii', data, off + 56)[1] == 5]

def is_code(a):
    return any(s <= a < s + l for s, l, _, _ in executable)

def file_offset(a):
    for s, l, o, _ in places:
        if s <= a < s + l:
            return o + (a - s)

byname, byaddr = {}, {}
roots = [0] + [struct.unpack_from('<QQI', data, off + 8)[1]
               for kind, off, _ in commands(data, 0) if kind == 0x35]
for at in roots:
    for kind, off, _ in commands(data, at):
        if kind == 0x2:
            sy, ct, st, _ = struct.unpack_from('<IIII', data, off + 8)
            for i in range(ct):
                na, _, _, _, v = struct.unpack_from('<IBBHQ', data, sy + i * 16)
                s = st + na
                name = data[s:data.index(b'\0', s)].decode(errors='replace')
                # An executable address always wins over one that is not.
                if name not in byname or (is_code(v) and not is_code(byname[name])):
                    byname[name] = v
                if is_code(v):
                    byaddr.setdefault(v, name)

if wanted not in byname:
    sys.exit("no symbol " + wanted)
addr = byname[wanted]
blob = data[file_offset(addr):file_offset(addr) + length]

md = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
print("%s at %#x" % (wanted, addr))
for ins in md.disasm(blob, addr):
    extra = ''
    for tok in ins.op_str.replace(',', ' ').replace(']', ' ').split():
        if tok.startswith('#0x'):
            try:
                t = int(tok[1:], 16)
            except ValueError:
                continue
            if t in byaddr:
                extra = '   ; ' + byaddr[t]
    print("  %#x  %-8s %s%s" % (ins.address, ins.mnemonic, ins.op_str, extra))
    if ins.mnemonic in ('ret', 'retab'):
        break
