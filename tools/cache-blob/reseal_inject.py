import struct, ctypes, hashlib, mmap
PRIS="/Users/abhiram/Documents/pac/UniXNU/out/ipsw/26C5035r/141-22145-021.dmg"
IMG="cxinj.dmg"; RSRC=0x31ac0000; NB=2004; EDIT=0x3eb3b20
lib=ctypes.CDLL("/usr/lib/libcompression.dylib"); LZ=0x702
def dec(src,cap=0x10000):
    src=bytes(src); d=ctypes.create_string_buffer(cap)
    n=lib.compression_decode_buffer(d,cap,src,len(src),None,LZ); return d.raw[:n]
def enc(src):
    src=bytes(src); cap=len(src)+0x1000; d=ctypes.create_string_buffer(cap)
    n=lib.compression_encode_buffer(d,cap,src,len(src),None,LZ); return d.raw[:n]
sha=lambda b: hashlib.sha256(bytes(b)).digest()
orig=open("sc05.orig","rb").read(); metal=open("sc05.metal3","rb").read()
pris=open(PRIS,'rb').read()
bm=list(struct.unpack_from('<%dI'%(NB+1),pris,RSRC)); FORKLEN=bm[NB]
fork=bytearray(pris[RSRC:RSRC+FORKLEN])
def decode_all(buf,bmp):
    w=bytearray()
    for i in range(NB):
        s=buf[bmp[i]:bmp[i+1]]
        if len(s)==65537 and s[0]==0xFF: w+=s[1:]
        else: w+=dec(bytes(s))
    return bytes(w)
israw=[ (bm[i+1]-bm[i]==65537 and fork[bm[i]]==0xFF) for i in range(NB)]
assert decode_all(fork,bm)==orig, "pristine decode mismatch"
print("pristine fork OK")
C=0x3eb0000; OLD=sha(orig[C:C+0x4000]); NEW=sha(metal[C:C+0x4000])
_fh=open(PRIS,"rb"); mm=mmap.mmap(_fh.fileno(),0,prot=mmap.PROT_READ)
cspos=None; s=0
while True:
    i=mm.find(OLD,s);
    if i<0: break
    s=i+1
    if RSRC<=i<RSRC+FORKLEN: cspos=i
assert cspos, "cs slot not found in fork"
csrel=cspos-RSRC; sb=max(i for i in range(NB) if bm[i]<=csrel)
assert israw[sb], "cs block not raw"
slotdec=sb*0x10000+(csrel-bm[sb]-1)
assert orig[slotdec:slotdec+32]==OLD
print("cs slot block",sb,"slotdec",hex(slotdec))
final=bytearray(metal); final[slotdec:slotdec+32]=NEW
chunkD=slotdec//0x4000
dh={4012:(OLD,NEW), chunkD:(sha(orig[chunkD*0x4000:chunkD*0x4000+0x4000]), sha(final[chunkD*0x4000:chunkD*0x4000+0x4000]))}
print("chunkD",chunkD)
BK=1003; seg=final[BK*0x10000:(BK+1)*0x10000]; e=enc(seg); assert dec(e)==bytes(seg)
oldslot=bm[BK+1]-bm[BK]; delta=oldslot-len(e); print("block1003",oldslot,"->",len(e),"delta",delta)
assert delta>=0
newbm=bm[:]
for i in range(BK+1,NB+1): newbm[i]-=delta
newfork=bytearray(struct.pack('<%dI'%(NB+1),*newbm))
for i in range(NB): newfork+= e if i==BK else fork[bm[i]:bm[i+1]]
csrel_new=csrel-delta
assert bytes(newfork[csrel_new:csrel_new+32])==OLD
newfork[csrel_new:csrel_new+32]=NEW
assert decode_all(newfork,newbm)==bytes(final), "re-decode != final"
print("NEW fork re-decodes to final EXACTLY")
newfork+=b'\x00'*delta; assert len(newfork)==FORKLEN
newsize=FORKLEN-delta
f=open(IMG,'r+b'); f.seek(RSRC); f.write(newfork)
# dstream size records
dsp=[]; s=0; szp=struct.pack('<Q',FORKLEN)
while True:
    i=mm.find(szp,s)
    if i<0: break
    s=i+1
    if not (RSRC<=i<RSRC+FORKLEN): dsp.append(i)
print("dstream size recs:",[hex(x) for x in dsp])
for off in dsp: f.seek(off); f.write(struct.pack('<Q',newsize))
for c,(o,n) in dh.items():
    s=0;p=0
    while True:
        i=mm.find(o,s)
        if i<0: break
        s=i+1
        if RSRC<=i<RSRC+FORKLEN: continue
        f.seek(i); f.write(n); p+=1
    print("chunk",c,"patched",p)
f.flush(); f.close(); mm.close()
print("DONE")
