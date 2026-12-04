#!/usr/bin/env python3
"""seed-add-metal-plugin.py BASE OUTPUT BUNDLE [DEST=SRC ...]

Stage a Metal plugin bundle into a copy of a packed Data seed.

The boot-time addon mount presents /private/var/ngpu/addons as a read-only
union over /System/Library/Extensions, which is where Metal looks for the
bundle an accelerator names in MetalPluginName. The kernel's addon writer
unpacks the payload's own addon into that directory too, but it does so after
the mount has already looked and found nothing: the files are there a minute
later, which is a minute too late. So the directory has to exist in the seed
the volume is made from.

BASE is not modified. The seed is a packed ramdisk -- only the blocks that
hold data -- so it is unpacked, mounted, written and packed again, which is
what UniXNU's own scripts/add-gpu-plugin-data.py does for its board.
"""
import plistlib
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

UNIXNU = Path(__file__).resolve().parents[2].parent / 'UniXNU'
sys.path.insert(0, str(UNIXNU / 'drivers/DarwinBoot/Test'))
import packed_ramdisk


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    base, output, bundle = (Path(a).resolve() for a in sys.argv[1:4])
    extra = []
    for pair in sys.argv[4:]:
        if '=' not in pair:
            sys.exit('Expected DEST=SRC, got ' + pair)
        dest, _, src = pair.partition('=')
        extra.append((dest.lstrip('/'), Path(src).resolve()))
    if output.exists():
        sys.exit('Refuse to overwrite ' + str(output))
    if not bundle.is_dir():
        sys.exit('No bundle at ' + str(bundle))

    logical, extents = packed_ramdisk.regions(base.read_bytes())
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='data-seed-', dir=output.parent) as td:
        raw = Path(td) / 'seed.raw'
        with raw.open('wb') as f:
            f.truncate(logical)
            for offset, data in extents:
                f.seek(offset)
                f.write(data)
        mount = Path(td) / 'mount'
        mount.mkdir()
        attached = plistlib.loads(subprocess.check_output(
            ['hdiutil', 'attach', '-imagekey', 'diskimage-class=CRawDiskImage', '-nobrowse',
             '-owners', 'off', '-mountpoint', str(mount), '-plist', str(raw)]))
        device = attached['system-entities'][0]['dev-entry']
        try:
            # A macOS Data volume, so /private/var is where it says it is.
            # (UniXNU's own script expects the iOS layout, whose root is the
            # var level and which has /mobile at the top.)
            if (mount / 'private/var').is_dir():
                ngpu = mount / 'private/var/ngpu'
            elif (mount / 'mobile').is_dir():
                ngpu = mount / 'ngpu'
            else:
                sys.exit('Neither /private/var nor /mobile in the seed; wrong base image?')
            target = ngpu / 'addons' / bundle.name
            if target.exists():
                shutil.rmtree(target)
            target.parent.mkdir(parents=True, exist_ok=True)
            for directory in (ngpu, ngpu / 'addons'):
                directory.chmod(0o755)
            shutil.copytree(bundle, target, symlinks=False)
            print('staged', target.relative_to(mount))
            # And anything else asked for, by its path on the volume: a
            # launchd job in Library/LaunchDaemons, a binary beside the
            # bundle. Parents are made and left world-readable.
            for dest, src in extra:
                where = mount / dest
                where.parent.mkdir(parents=True, exist_ok=True)
                for part in where.parents:
                    if part == mount:
                        break
                    part.chmod(0o755)
                if src.is_dir():
                    if where.exists():
                        shutil.rmtree(where)
                    shutil.copytree(src, where, symlinks=False)
                else:
                    shutil.copy2(src, where)
                    where.chmod(0o755 if src.stat().st_mode & 0o111 else 0o644)
                print('staged', dest)
        finally:
            subprocess.run(['hdiutil', 'detach', '-quiet', device], check=False)
        packed_ramdisk.pack(raw, output)
        print('wrote', output, output.stat().st_size, 'bytes')


main()
