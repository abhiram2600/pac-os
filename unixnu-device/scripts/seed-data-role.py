#!/usr/bin/env python3
"""seed-data-role.py BASE.dbr OUTPUT.dbr [--role D]

Give the Data volume of a packed seed its APFS role.

The seed that make-macos-data-seed.py writes has no role on its volume: APFS
says so on every boot -- "Volume Data role 0x0 is not a System or Data
volume" -- and launchd asks APFS for the Data volume by role, with
fsctl(APFSIOC_GET_DEV_BY_ROLE), and carries a message for when that fails.
With no role there is no answer, and launchd ends early boot by killing
itself instead of printing "Early boot complete".

The work is the same shape as seed-data-grow.py: unpack the seed into a raw
image, attach it without mounting, ask diskutil to change the role, detach,
and pack it again. Attaching an image and changing a volume's role both need
root, so this runs under sudo; nothing else about it does.
"""
import argparse
import json
import plistlib
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path

UNIXNU = Path.home() / 'Documents/pac/UniXNU'
sys.path.insert(0, str(UNIXNU / 'drivers/DarwinBoot/Test'))
sys.path.insert(0, str(UNIXNU / 'scripts'))
import packed_ramdisk


def run(*args):
    return subprocess.run(args, capture_output=True, check=True, text=True).stdout


def attached_devices(attached):
    store = reference = None
    for entity in attached['system-entities']:
        kind = entity.get('content-hint', '')
        device = entity['dev-entry']
        if kind == 'GUID_partition_scheme' or store is None:
            store = store or device
        if 'APFS' in str(entity.get('volume-kind', '')) or kind.startswith('41504653'):
            reference = device
    return store, reference


def find_volume(store, expected_uuid):
    """The volume of the seed's container, by the container UUID the image carries."""
    for _ in range(30):
        try:
            listing = plistlib.loads(run('diskutil', 'apfs', 'list', '-plist').encode())
        except subprocess.CalledProcessError:
            listing = None
        if listing:
            for container in listing.get('Containers', []):
                if str(container.get('ContainerUUID', '')).lower() == expected_uuid.lower():
                    volumes = container.get('Volumes', [])
                    if volumes:
                        return volumes[0]['DeviceIdentifier']
        subprocess.run(['sleep', '1'], check=False)
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('base', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--role', default='D', help='the APFS role, as diskutil names it (default: D, Data)')
    args = parser.parse_args()

    if args.output.exists():
        sys.exit('Refuse to overwrite ' + str(args.output))

    blob = args.base.read_bytes()
    logical, extents = packed_ramdisk.regions(blob)
    args.output.parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix='data-role-', dir=args.output.parent) as scratch:
        raw = Path(scratch) / 'seed.raw'
        with raw.open('wb') as handle:
            handle.truncate(logical)
            for offset, data in extents:
                handle.seek(offset)
                handle.write(data)

        header = raw.open('rb').read(4096)
        if header[32:36] != b'NXSB':
            sys.exit('The seed does not start with an APFS container')
        container_uuid = str(uuid.UUID(bytes=header[72:88]))

        attached = plistlib.loads(run('hdiutil', 'attach', '-imagekey', 'diskimage-class=CRawDiskImage',
                                      '-nomount', '-nobrowse', '-plist', str(raw)).encode())
        store, reference = attached_devices(attached)
        try:
            volume = find_volume(store, container_uuid)
            if volume is None:
                sys.exit('The seed container did not appear')
            print(f'Setting the role of {volume} to {args.role}', flush=True)
            print(run('diskutil', 'apfs', 'changeVolumeRole', volume, args.role).strip(), flush=True)
        finally:
            subprocess.run(['hdiutil', 'detach', store, '-force'], capture_output=True, check=True)

        header = raw.open('rb').read(4096)
        if header[32:36] != b'NXSB' or str(uuid.UUID(bytes=header[72:88])) != container_uuid:
            sys.exit('The image changed in a way it should not have')
        metadata = packed_ramdisk.pack(raw, args.output)

    print(json.dumps(dict(base=str(args.base), role=args.role, **metadata), indent=2))


if __name__ == '__main__':
    main()
