#!/usr/bin/env python3
"""diff-iomfb-abi.py HEADER VTABLE

Line up the display class this project borrowed against the one this board
has to run in.

IOMobileFramebufferABI.h describes IOMobileFramebufferLegacy as macOS 26.5
built it, and annotates every method with its slot. This board runs 27.3,
where the class has ten more slots. Nothing says where the ten went.

Both sides are ordered lists of method names, so an alignment says it: what
matches, what was inserted, what was removed, and -- the part that matters --
which slots the header names that this build leaves pure virtual, which is
exactly the set a driver here has to implement.
"""
import difflib
import re
import sys
from pathlib import Path


def header_order(path):
    # A slot can be annotated twice: the legacy class re-declares the base
    # class's methods when it overrides them, with the same number. Eighty-three
    # of them are, so taking every annotation gives 294 for 211 slots and the
    # alignment goes to pieces. The later declaration is the one that counts.
    by_slot = {}
    for line in Path(path).read_text().splitlines():
        found = re.search(r'virtual[^;]*?(\w+)\s*\(.*?//\s*(\d+)\s', line)
        if found:
            by_slot[int(found.group(2))] = found.group(1)
    # And the handful of IOService methods the header names in passing --
    # free, init, probe, start -- are not this class's own. The class begins
    # where its own first method does, and comparing below that lines the
    # IOService half of two different kernels up against each other for no
    # purpose.
    own = sorted(by_slot.items())
    first = max(slot for slot, _ in own if slot < 280)
    return [(slot, name) for slot, name in own if slot >= first]


def vtable_order(path):
    out = []
    for line in Path(path).read_text().splitlines():
        parts = line.split(None, 2)
        if len(parts) < 2:
            continue
        name = parts[2].strip() if len(parts) > 2 else ''
        method = re.match(r'.*?::(\w+)\(', name)
        out.append((int(parts[0]), method.group(1) if method else name))
    return out


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    reference = header_order(sys.argv[1])
    ours = vtable_order(sys.argv[2])
    first = reference[0][0]

    left = [name for _, name in reference]
    right = [name for slot, name in ours if slot >= first]

    print('header: %d slots, %d..%d' % (len(reference), reference[0][0], reference[-1][0]))
    print('this board: %d slots from %d' % (len(right), first))

    matcher = difflib.SequenceMatcher(None, left, right, autojunk=False)
    print('agreement: %.1f%%\n' % (100 * matcher.ratio()))

    for tag, i1, i2, j1, j2 in matcher.get_opcodes():
        if tag == 'equal':
            continue
        here = first + j1
        if tag == 'replace' and all(x == '___cxa_pure_virtual' for x in right[j1:j2]):
            for step, name in enumerate(left[i1:i2]):
                print('slot %-4d %s   (pure here; the header implements it)' % (here + step, name))
        elif tag == 'insert':
            print('slot %-4d added in this build: %s' % (here, ', '.join(right[j1:j2])))
        elif tag == 'delete':
            print('          gone from this build: %s' % ', '.join(left[i1:i2]))
        else:
            print('slot %-4d %s -> %s' % (here, ', '.join(left[i1:i2]), ', '.join(right[j1:j2])))


main()
