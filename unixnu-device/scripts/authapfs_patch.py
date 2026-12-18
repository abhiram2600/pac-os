#!/usr/bin/env python3
"""authapfs_patch.py KERNEL.macho

Defeat the APFS sealed-volume node check so the kernel accepts the modified
SystemOS (cache-injected dyld cache + re-sealed vroot). In authapfs_validate_node
the decision after the hash compare is `cbz w0, <success>` at VA 0xfffffff00b7fdc68
(file 0x47f9c68 in this kernelcache); replacing it with an unconditional branch to
the same success target makes every node validate (full node population still runs;
only the pass/fail verdict is forced). This is the "final minimal set" node patch
(CLAUDE.md 2026-12-11 / cont17). The site is in the kernel proper (same macOS 27.3
build each time), so the VA is stable; the patch VERIFIES the instruction before
writing and refuses if it is not the expected CBZ.

VERIFIED (cont17): VA 0x..b7fdc68 -> word 0x34ffe140 = CBZ W0, 0x..b7fd890.
"""
import sys, struct
from pathlib import Path

AUTHAPFS_VA = 0xfffffff00b7fdc68   # authapfs_validate_node: cbz w0, <success>

def segmap(data):
    ncmds, = struct.unpack_from('<I', data, 16); off = 32; segs = []
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<II', data, off)
        if cmd == 0x19:
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<QQQQ', data, off+24)
            segs.append((vmaddr, vmsize, fileoff, filesize))
        off += cmdsize
    return segs

def vm2file(segs, va):
    for vmaddr, vmsize, fileoff, filesize in segs:
        if vmaddr <= va < vmaddr+vmsize and va-vmaddr < filesize:
            return fileoff + (va-vmaddr)
    raise SystemExit('VA %#x not mapped' % va)

def main():
    if len(sys.argv) != 2: sys.exit(__doc__)
    p = Path(sys.argv[1]); data = bytearray(p.read_bytes())
    if struct.unpack_from('<I', data, 0)[0] != 0xfeedfacf: sys.exit('not a 64-bit Mach-O')
    segs = segmap(data)
    fo = vm2file(segs, AUTHAPFS_VA)
    w, = struct.unpack_from('<I', data, fo)
    # expect CBZ W0 (sf=0): bits 31..24 == 0x34, Rt==0
    if (w >> 24) & 0xff != 0x34 or (w & 0x1f) != 0:
        sys.exit('authapfs site %#x is %#010x, not `cbz w0,...` -- kernel changed; aborting' % (AUTHAPFS_VA, w))
    imm = (w >> 5) & 0x7ffff
    if imm & 0x40000: imm -= 0x80000
    target = AUTHAPFS_VA + imm*4
    # encode unconditional B to the same target
    boff = (target - AUTHAPFS_VA) >> 2
    bword = 0x14000000 | (boff & 0x3ffffff)
    struct.pack_into('<I', data, fo, bword)
    p.write_bytes(data)
    print('authapfs: %#x (file %#x) CBZ W0,%#x (%#010x) -> B %#x (%#010x)' %
          (AUTHAPFS_VA, fo, target, w, target, bword))

if __name__ == '__main__': main()
