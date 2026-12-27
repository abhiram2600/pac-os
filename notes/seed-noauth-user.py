#!/usr/bin/env python3
"""seed-noauth-user.py BASE.img OUTPUT.img [--user test]

Make the seed's auto-login user a NO-AUTH user: strip authentication_authority and
ShadowHashData from /private/var/db/dslocal/nodes/Default/users/<user>.plist, leaving
passwd=********. With no authentication_authority, loginwindow's auto-login logs the
user in WITHOUT a password/keychain/keybag check -- which is how the reference port
reaches a desktop on a board with no Secure Enclave (our cont31 wall: first-login
keychain/keybag auth fails; a no-auth user never touches it).

Same unpack/attach/repack shape as seed-data-role.py, but it MOUNTS the Data volume
read-write to edit the user plist. Attaching + mounting + editing a root-owned plist
need root: run under sudo. Only touches the given seed image (inside pac); writes a
new OUTPUT, never the laptop's own disk or anything outside pac.

    sudo python3 notes/seed-noauth-user.py \
        ~/Documents/pac/UniXNU/out/stallion/macos-27.3-26C5035r/stallion_macos/data-seed-role.img \
        ~/Documents/pac/UniXNU/out/stallion/macos-27.3-26C5035r/stallion_macos/data-seed-role.img.noauth \
        --user test
"""
import argparse, json, plistlib, subprocess, sys, tempfile, uuid, time
from pathlib import Path

UNIXNU = Path.home() / 'Documents/pac/UniXNU'
sys.path.insert(0, str(UNIXNU / 'drivers/DarwinBoot/Test'))
import packed_ramdisk

def run(*a):
    return subprocess.run(a, capture_output=True, check=True, text=True).stdout

def attached_devices(attached):
    store = reference = None
    for e in attached['system-entities']:
        kind = e.get('content-hint', ''); dev = e['dev-entry']
        if kind == 'GUID_partition_scheme' or store is None:
            store = store or dev
        if 'APFS' in str(e.get('volume-kind', '')) or kind.startswith('41504653'):
            reference = dev
    return store, reference

def find_volume(store, expected_uuid):
    for _ in range(30):
        try:
            listing = plistlib.loads(run('diskutil', 'apfs', 'list', '-plist').encode())
        except subprocess.CalledProcessError:
            listing = None
        if listing:
            for c in listing.get('Containers', []):
                if str(c.get('ContainerUUID','')).lower() == expected_uuid.lower():
                    vols = c.get('Volumes', [])
                    if vols:
                        return vols[0]['DeviceIdentifier']
        time.sleep(1)
    return None

def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('base', type=Path); p.add_argument('output', type=Path)
    p.add_argument('--user', default='test')
    a = p.parse_args()
    if a.output.exists(): sys.exit('Refuse to overwrite ' + str(a.output))

    blob = a.base.read_bytes()
    logical, extents = packed_ramdisk.regions(blob)
    a.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='noauth-', dir=a.output.parent) as scratch:
        raw = Path(scratch) / 'seed.raw'
        with raw.open('wb') as h:
            h.truncate(logical)
            for off, data in extents:
                h.seek(off); h.write(data)
        header = raw.open('rb').read(4096)
        if header[32:36] != b'NXSB': sys.exit('seed is not an APFS container')
        cuuid = str(uuid.UUID(bytes=header[72:88]))
        mnt = Path(scratch) / 'mnt'; mnt.mkdir()
        attached = plistlib.loads(run('hdiutil','attach','-imagekey','diskimage-class=CRawDiskImage',
                                      '-nomount','-nobrowse','-plist', str(raw)).encode())
        store, vol = attached_devices(attached)
        try:
            # Use the APFS volume device straight from the attach result; diskutil's
            # `apfs list` omits ContainerUUID on some macOS versions, so matching by it fails.
            if vol is None: sys.exit('no APFS volume in the attached seed: ' + str([e.get('dev-entry') for e in attached['system-entities']]))
            # Mount at the default point (/Volumes/<name>); a custom -mountPoint can be refused.
            run('diskutil','mount', vol)
            info = plistlib.loads(run('diskutil','info','-plist', vol).encode())
            mp = Path(info['MountPoint'])
            print('mounted', vol, 'at', mp, flush=True)
            up = mp / 'private/var/db/dslocal/nodes/Default/users' / (a.user + '.plist')
            if not up.exists():
                here = sorted(p.name for p in (mp/'private/var/db/dslocal/nodes/Default/users').glob('*.plist')) if (mp/'private/var/db/dslocal/nodes/Default/users').exists() else '(users dir missing)'
                run('diskutil','unmount', vol)
                sys.exit('user plist not found: %s ; users present: %s' % (up, here))
            rec = plistlib.loads(up.read_bytes())
            removed = [k for k in ('authentication_authority','ShadowHashData','_writers_passwd') if k in rec]
            for k in removed: rec.pop(k, None)
            rec['passwd'] = ['********']
            up.write_bytes(plistlib.dumps(rec, fmt=plistlib.FMT_XML))
            print('stripped keys:', removed, '-> user', a.user, 'is now no-auth', flush=True)
            run('diskutil','unmount', vol)
        finally:
            subprocess.run(['hdiutil','detach', store,'-force'], capture_output=True, check=True)
        header = raw.open('rb').read(4096)
        if header[32:36] != b'NXSB' or str(uuid.UUID(bytes=header[72:88])) != cuuid:
            sys.exit('image changed unexpectedly')
        meta = packed_ramdisk.pack(raw, a.output)
    print(json.dumps(dict(base=str(a.base), output=str(a.output), user=a.user, **meta), indent=2))

if __name__ == '__main__':
    main()
