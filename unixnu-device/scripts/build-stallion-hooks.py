#!/usr/bin/env python3
"""Compile the board's own kernel hooks into an archive for the kernel link.

The kernel refers to a few symbols that no shared component defines and that
every board is expected to supply. They are compiled with the exact flags the
kernel itself was built with, taken from a compile record the kernel build
leaves behind, so the result cannot disagree with the kernel about its ABI.
"""
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
# Each source becomes one object in the archive. They are compiled with the
# flags the kernel itself was built with, taken from a compile record the
# kernel build leaves behind, so they cannot disagree with it about its ABI.
SOURCES = ['StallionBoardHooks.cpp', 'StallionUfs.cpp', 'StallionWatchdog.cpp',
           'KeyStoreProbe.cpp', 'StallionDisplay.cpp', 'StallionMobileDisplay.cpp', 'Mali.cpp']
# The build tree links this board's package under a name taken from the board
# description, and that name is not ours to choose freely: the step that
# publishes volumes searches one fixed name. So the sources are looked for
# under either, rather than one being hard-coded here and quietly breaking
# when the other is in use.
KIT_DIRS = ['kits/sheng', 'kits/stallion']
OUT = ROOT / 'build/stallion-hooks'

record_path = (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT'
               / 'IOPlatformExpert.cpo.json')
if not record_path.is_file():
    raise SystemExit(f'no kernel compile record yet: {record_path}')
record = json.loads(record_path.read_text().strip().rstrip(','))

OUT.mkdir(parents=True, exist_ok=True)
objects, log = [], []

for name in SOURCES:
    source = next((ROOT / directory / name for directory in KIT_DIRS
                   if (ROOT / directory / name).is_file()), None)
    if source is None:
        raise SystemExit(f'{name} is not under any of {KIT_DIRS} in {ROOT}')
    obj = OUT / (name.removesuffix('.cpp') + '.o')
    command, index, arguments = [], 0, record['arguments']
    while index < len(arguments):
        value = arguments[index]
        if value == record['file']:
            command.append(str(source))
        elif value == '-o':
            command.extend(['-o', str(obj)])
            index += 1
        elif value == '-Xclang' and arguments[index + 1].startswith('-W'):
            index += 1
        elif not value.startswith('-W'):
            command.append(value)
        index += 1
    command.extend(['-Wall', '-Wextra', '-Werror'])

    result = subprocess.run(command, cwd=record['directory'], stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True)
    log.append(f'=== {name} ===\n' + result.stdout)
    if result.returncode:
        (OUT / 'compile.log').write_text('\n'.join(log))
        raise SystemExit(result.stdout[-3000:])
    objects.append(str(obj))

(OUT / 'compile.log').write_text('\n'.join(log))

archive = OUT / 'libStallionHooks.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', str(archive), *objects], check=True)
print(f'stallion board hooks: {archive.name} ({len(objects)} objects)')
