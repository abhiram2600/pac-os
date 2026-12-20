#!/usr/bin/env python3
"""Generate the auto-login overlay files OFFLINE (no sudo) for the union-bindfs
injection path (cont30r). Produces, under an output dir:
  etc/kcpassword                         -- obfuscated password for <user>
  Preferences/com.apple.loginwindow.plist-- autoLoginUser=<user>, GuestEnabled=false
  shadowhashdata.bin                     -- SALTED-SHA512-PBKDF2 blob to splice into the
                                            dslocal user's ShadowHashData (preserve other keys)
These get staged into /private/var/ngpu/<overlay dirs> and union-bindfs-mounted (root, on-device)
over /private/etc, /Library/Preferences, and dslocal -- no host sudo needed.
"""
import hashlib, os, plistlib, sys
from pathlib import Path
KEY=bytes([0x7D,0x89,0x52,0x23,0xD2,0xBC,0xDD,0xEA,0xA3,0xB9,0x1F])
def kcpassword(pw):
    b=pw.encode()+b'\x00'
    while len(b)%12: b+=b'\x00'
    return bytes(c ^ KEY[i%len(KEY)] for i,c in enumerate(b))
def shadowhash(pw, iterations=45000):
    salt=os.urandom(32)
    entropy=hashlib.pbkdf2_hmac('sha512', pw.encode(), salt, iterations, dklen=128)
    return plistlib.dumps({"SALTED-SHA512-PBKDF2":{"entropy":entropy,"salt":salt,"iterations":iterations}},fmt=plistlib.FMT_BINARY)
def main():
    user=sys.argv[1] if len(sys.argv)>1 else "admin"
    pw=sys.argv[2] if len(sys.argv)>2 else "test"
    out=Path(sys.argv[3] if len(sys.argv)>3 else "autologin-overlay")
    (out/"etc").mkdir(parents=True,exist_ok=True); (out/"Preferences").mkdir(parents=True,exist_ok=True)
    (out/"etc/kcpassword").write_bytes(kcpassword(pw))
    (out/"Preferences/com.apple.loginwindow.plist").write_bytes(
        plistlib.dumps({"autoLoginUser":user,"GuestEnabled":False},fmt=plistlib.FMT_XML))
    (out/"shadowhashdata.bin").write_bytes(shadowhash(pw))
    print(f"wrote overlay for {user}:{pw} under {out}/ (kcpassword, loginwindow.plist, shadowhashdata.bin)")
if __name__=="__main__": main()
