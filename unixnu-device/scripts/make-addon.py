#!/usr/bin/env python3
"""make-addon.py OUT.bin [--from IN.bin] [PATH=SRC ...]

Build the payload's addon file (NGPUADD2), the one the kernel unpacks into
the Data volume at boot with gpu-addon=1.

Entries are named by the path the kernel writes them to, below
/private/var/ngpu, with two prefixes it treats specially: `GPUBundles/` goes
to /Library/GPUBundles, where macOS looks for the bundle an accelerator names
in MetalPluginName, and `libexecshim/` and `bootshim/` are shown over
/usr/libexec and apfs.fs's tools.

With --from, every entry of that addon is carried over first; a later PATH=SRC
of the same name replaces it, which is how one file of a working addon is
changed without rebuilding the rest. A directory source adds every file
below it.

Layout, little endian: "NGPUADD2", u32 count, u32 0, u64 the whole file's
length; then per file u32 path bytes including its NUL, u32 mode, u64 size, u64 compressed
size, the path padded to eight, the zlib stream padded to eight.
"""
import struct
import sys
import zlib
from pathlib import Path


def pad(data):
    return data + bytes(-len(data) % 8)


def read_addon(path):
    blob = Path(path).read_bytes()
    if blob[:8] != b'NGPUADD2':
        sys.exit('not an addon: ' + str(path))
    count = struct.unpack_from('<I', blob, 8)[0]
    at, out = 24, []
    for _ in range(count):
        plen, mode, size, packed = struct.unpack_from('<IIQQ', blob, at)
        at += 24
        name = blob[at:at + plen - 1].decode()
        at += (plen + 7) & ~7
        out.append((name, mode, zlib.decompress(blob[at:at + packed])))
        at += (packed + 7) & ~7
    return out


def main():
    args = sys.argv[1:]
    if not args:
        sys.exit(__doc__)
    out = Path(args[0])
    entries, index = [], {}

    def add(name, mode, data):
        if name in index:
            entries[index[name]] = (name, mode, data)
        else:
            index[name] = len(entries)
            entries.append((name, mode, data))

    rest = args[1:]
    while rest:
        item = rest.pop(0)
        if item == '--from':
            for name, mode, data in read_addon(rest.pop(0)):
                add(name, mode, data)
            continue
        if '=' not in item:
            sys.exit('Expected PATH=SRC, got ' + item)
        name, _, source = item.partition('=')
        src = Path(source)
        if src.is_dir():
            for file in sorted(p for p in src.rglob('*') if p.is_file()):
                mode = 0o755 if file.stat().st_mode & 0o111 else 0o644
                add('%s/%s' % (name.rstrip('/'), file.relative_to(src)), mode, file.read_bytes())
        else:
            mode = 0o755 if src.stat().st_mode & 0o111 else 0o644
            add(name, mode, src.read_bytes())

    body = b''
    for name, mode, data in entries:
        path = name.encode() + b'\0'
        packed = zlib.compress(data, 9)
        body += struct.pack('<IIQQ', len(path), mode, len(data), len(packed))
        body += pad(path) + pad(packed)
    # The total is the whole file's length, header included, and the loader
    # refuses the boot outright if it disagrees -- with EFI_COMPROMISED_DATA,
    # which says nothing about which of the things it verifies was wrong. It
    # cost two boots to learn that it was this and not the trust bundle.
    out.write_bytes(b'NGPUADD2' + struct.pack('<IIQ', len(entries), 0, 24 + len(body)) + body)
    print('%s: %d files' % (out, len(entries)))
    for name, mode, data in entries:
        print('  %-58s %o %d' % (name, mode, len(data)))


main()
