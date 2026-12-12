import subprocess, re, struct, sys
OBJ=sys.argv[1]; BASE=int(sys.argv[2],16); OUT=sys.argv[3]
# section layout
lo=subprocess.run(['otool','-l',OBJ],capture_output=True,text=True).stdout
def sect(name):
    m=re.search(r'sectname '+name+r'.*?addr 0x([0-9a-f]+).*?size 0x([0-9a-f]+).*?offset (\d+)', lo, re.S)
    return int(m.group(1),16),int(m.group(2),16),int(m.group(3))
taddr,tsize,toff=sect('__text'); caddr,csize,coff=sect('__cstring')
raw=open(OBJ,'rb').read()
text=bytearray(raw[toff:toff+tsize]); cstr=raw[coff:coff+csize]
# symbol values
nm=subprocess.run(['nm','-a',OBJ],capture_output=True,text=True).stdout
symval={}
for line in nm.splitlines():
    m=re.match(r'([0-9a-f]+) [aAsStT] (\S+)',line)
    if m: symval[m.group(2)]=int(m.group(1),16)
def target_vmaddr(sym):
    v=symval[sym]
    if sym.endswith('_ABS'): return v           # absolute cache vmaddr
    return BASE + v                              # local (string) : section addr already absolute within image (addr 0x198..)
# relocations
rr=subprocess.run(['otool','-rv',OBJ],capture_output=True,text=True).stdout
relocs=[]
for line in rr.splitlines():
    m=re.match(r'([0-9a-f]{8})\s+\S+\s+\S+\s+\S+\s+(PAGE21|PAGOF12)\s+\S+\s+(\S+)',line)
    if m: relocs.append((int(m.group(1),16), m.group(2), m.group(3)))
def patch(off, val):
    struct.pack_into('<I', text, off, val)
def get(off):
    return struct.unpack_from('<I', text, off)[0]
for addr,typ,sym in relocs:
    instr=BASE+addr; tgt=target_vmaddr(sym)
    w=get(addr)
    if typ=='PAGE21':
        delta=( (tgt & ~0xfff) - (instr & ~0xfff) ) >> 12
        immlo=delta & 3; immhi=(delta>>2) & 0x7ffff
        w &= ~((3<<29)|(0x7ffff<<5))
        w |= (immlo<<29)|(immhi<<5)
    else: # PAGOF12 on ADD immediate
        imm12=tgt & 0xfff
        w &= ~(0xfff<<10)
        w |= (imm12<<10)
    patch(addr,w)
blob=bytes(text)+cstr
open(OUT,'wb').write(blob)
print("blob bytes:",len(blob),"(text %d + cstr %d)"%(tsize,csize), "fits 676" if len(blob)<=676 else "OVER")
print("entry at BASE=%#x; cstring at %#x"%(BASE, BASE+caddr))
