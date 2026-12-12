#!/usr/bin/env python3
# dyld-shared-cache objc parser for the 26C5035r SystemOS cache (path-I renderer).
# Builds a global vmaddr->(subcache,fileoff) map from every subcache header's mappings,
# decodes arm64e chained-fixup pointers (plain rebase: target=raw&0x7ffffffffff [43b] or,
# if auth bit63, target=raw&0xffffffff; runtime = 0x180000000 + target), and walks a dylib's
# __objc_classlist -> class_ro_t {name@+0x18, baseMethods@+0x20} -> RELATIVE method_list_t
# (entsize&0x80000000; method_t = {int32 nameOff, int32 typesOff, int32 impOff}, 12B).
# Run from .../System/Library/dyld inside the mounted cache.
import struct,glob,sys
BASE=0x180000000
maps=[]
for f in sorted(glob.glob("dyld_shared_cache_arm64e*")):
    if f.endswith((".map",".atlas")): continue
    h=open(f,"rb").read(0x2000)
    if h[:7]!=b'dyld_v1': continue
    mo,mc=struct.unpack_from("<II",h,0x10)
    for i in range(mc):
        a,s,fo,_,_=struct.unpack_from("<QQQII",h,mo+i*32)
        if s: maps.append((a,s,f,fo))
maps.sort(); _c={}
def rd(va,n):
    for a,s,f,fo in maps:
        if a<=va<a+s:
            if f not in _c:_c[f]=open(f,"rb").read()
            return _c[f][fo+(va-a):fo+(va-a)+n]
    return None
def deptr(raw):
    if not raw: return 0
    return BASE+((raw&0xffffffff) if (raw>>63)&1 else (raw&0x7ffffffffff))
def rdp(va):
    b=rd(va,8); return deptr(struct.unpack_from("<Q",b,0)[0]) if b else 0
def rdstr(va):
    o=b"";k=0
    while True:
        c=rd(va+k,32)
        if not c:break
        if b'\0' in c:o+=c[:c.index(b'\0')];break
        o+=c;k+=32
    return o.decode('latin1','replace')
def classes(classlist_va,count):
    for i in range(count):
        b=rd(classlist_va+i*8,8)
        if not b: continue
        cls=deptr(struct.unpack_from("<Q",b,0)[0])
        yield cls
def class_ro(cls):
    b=rd(cls+0x20,8)
    return (deptr(struct.unpack_from("<Q",b,0)[0]) & ~0x7) if b else 0
def methods(cls):
    ro=class_ro(cls)
    ml=rdp(ro+0x20)
    out=[]
    if ml:
        hb=rd(ml,8)
        if hb:
            es,cnt=struct.unpack_from("<II",hb,0)
            rel=(es&0x80000000)!=0; ent=12 if rel else 24
            for k in range(cnt):
                m=ml+8+k*ent; mb=rd(m,ent)
                if not mb: continue
                if rel:
                    nameOff,typesOff,impOff=struct.unpack_from("<iii",mb,0)
                    sel=rdstr(rdp(m+nameOff))
                    out.append((sel, (m+8+impOff)&0xffffffffffffffff, m+8))
    return ro,ml,out
if __name__=="__main__":
    # AGXMetalG19P classlist (26C5035r): vmaddr 0x2693bfd38 size 0x270
    cl=0x2693bfd38; n=0x270//8
    want=sys.argv[1] if len(sys.argv)>1 else "AGXPrincipalDevice"
    for cls in classes(cl,n):
        ro=class_ro(cls); name=rdstr(rdp(ro+0x18))
        if name==want:
            c=cls
            print(f"{name} cls {cls:#x} ro {ro:#x}")
            for _ in range(10):
                ro,ml,ms=methods(c)
                cn=rdstr(rdp(ro+0x18))
                print(f"  [{cn}] methlist {ml:#x} ({len(ms)})")
                for sel,imp,fld in ms:
                    print(f"     {sel}  imp {imp:#x} impOffField {fld:#x}")
                sb=rd(c+0x8,8); c=deptr(struct.unpack_from("<Q",sb,0)[0]) if sb else 0
                if not c: break
            break
