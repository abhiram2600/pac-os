#!/usr/bin/env python3
"""trust-append-category.py IN OUT CATEGORY:CDHASH [CATEGORY:CDHASH ...]

Copy a trust bundle (the layout bundle-ipsw-trust.py makes) and append one
version-2 module holding the given CDHashes, each with the constraint
category it is given. Apple's own modules are copied byte for byte; the
kernel loads the new one as an engineering module.

The category is the fourth field of a version-2 entry, after the hash, the
hash type and the flags. It is what a launch constraint is checked against,
so a replacement for a constrained system service needs the same category
its original has -- being in a trust cache at all is only enough for a
service nothing constrains. Apple's static cache uses sixteen different
categories across its eighteen thousand entries, so this is per hash rather
than per module.
"""
import struct
import sys
import uuid
from pathlib import Path

if len(sys.argv) < 4:
    sys.exit(__doc__)

data = Path(sys.argv[1]).read_bytes()
count = struct.unpack_from('<I', data)[0]
starts = list(struct.unpack_from(f'<{count}I', data, 4)) + [len(data)]
modules = [data[starts[i]:starts[i + 1]] for i in range(count)]

entries = []
for argument in sys.argv[3:]:
    category, _, digest = argument.partition(':')
    raw = bytes.fromhex(digest)
    if len(raw) != 20:
        sys.exit('CDHashes are 20 bytes')
    entries.append((raw, int(category, 0)))
entries.sort()

ident = uuid.uuid5(uuid.NAMESPACE_URL,
                   'org.unixnu.owner:' + ''.join(h.hex() for h, _ in entries)).bytes
module = struct.pack('<I16sI', 2, ident, len(entries))
for digest, category in entries:
    # hash type 2 (SHA-256 truncated), no flags, then the category.
    module += digest + bytes([2, 0, category & 0xff, 0])
modules.append(module)

head = struct.pack('<I', len(modules))
offset = 4 + 4 * len(modules)
offsets = b''
for piece in modules:
    offsets += struct.pack('<I', offset)
    offset += len(piece)
Path(sys.argv[2]).write_bytes(head + offsets + b''.join(modules))
print(f'{sys.argv[2]}: {count} -> {len(modules)} modules, last has {len(entries)} hashes '
      f'({", ".join(f"{c}:{h.hex()[:8]}" for h, c in entries)})')
