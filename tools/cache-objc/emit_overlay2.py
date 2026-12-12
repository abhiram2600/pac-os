import subprocess,struct,json
DI="/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/dyld_info"
V=0x2542e4000; MAPVM=0x250400000           # stub placement in .48
ENTRY05=0x1942b3b20                          # getMetalPluginClassForService (.05) runtime-unslid
STUBS=0x574; NST=0x40//16                     # pac_overlay.dylib __auth_stubs
ENTRY_OFF=0x4b0                               # pac_get_metal_plugin_class
exp=json.load(open('cache_exports.json'))['all']
alias={'_memset':'__platform_memset','_bzero':'___bzero'}
def sym(n):
    if n in exp: return exp[n]
    if n in alias and alias[n] in exp: return exp[alias[n]]
    return None
dyl=open('pac_overlay.dylib','rb').read()
assert len(dyl)>=0x8000
blob=bytearray(dyl[0:0x8000])
fix=subprocess.run([DI,'pac_overlay.dylib','-fixups'],capture_output=True,text=True).stdout
got_sym={}; rebases=[]; binds=[]
for line in fix.splitlines():
    p=line.split()
    if len(p)>=5 and p[2].startswith('0x'):
        addr=int(p[2],16)
        if p[3]=='rebase': rebases.append((addr,int(p[4],16)))
        elif 'bind' in p[3]:
            name=p[4].split('/')[-1]; binds.append((addr,name))
            if '__auth_got' in p[1] or '__got' in p[1]: got_sym[addr]=name
nb=0
for addr,name in binds:
    a=sym(name); assert a is not None,"unresolved "+name
    struct.pack_into('<Q',blob,addr,a); nb+=1
for addr,tgt in rebases:
    struct.pack_into('<Q',blob,addr,(V+tgt)&0xffffffffffffffff)
def movz(rd,i,sh): return 0xD2800000|(sh<<21)|((i&0xffff)<<5)|rd
def movk(rd,i,sh): return 0xF2800000|(sh<<21)|((i&0xffff)<<5)|rd
BR16=0xD61F0000|(16<<5)
ns=0
for i in range(NST):
    so=STUBS+i*16
    adrp=struct.unpack_from('<I',blob,so)[0]; add_=struct.unpack_from('<I',blob,so+4)[0]
    immlo=(adrp>>29)&3; immhi=(adrp>>5)&0x7ffff; imm=(immhi<<2)|immlo
    if imm&(1<<20): imm-=(1<<21)
    page=(so&~0xfff)+(imm<<12); got=page+((add_>>10)&0xfff)
    name=got_sym.get(got); a=sym(name) if name else None
    assert a is not None,("stub %#x got %#x sym %s"%(so,got,name))
    struct.pack_into('<IIII',blob,so,movz(16,a&0xffff,0),movk(16,(a>>16)&0xffff,1),movk(16,(a>>32)&0xffff,2),BR16)
    ns+=1
sc=bytearray(open('sc48.orig','rb').read())
boff=V-MAPVM; sc[boff:boff+0x8000]=blob
open('sc48.stub','wb').write(sc)
# .05 cross-subcache trampoline bytes (write at getMetalPluginClassForService 0x3eb3b20 in sc05)
def enc_imm(val):  # 3x movz/movk for a 48-bit const into reg
    return val
TGT=V+ENTRY_OFF  # 0x2542e44b0
tr=[]
tr.append(0x10000009)                 # adr x9, . (offset 0 -> x9=PC)
tr+= [movz(10,ENTRY05&0xffff,0),movk(10,(ENTRY05>>16)&0xffff,1),movk(10,(ENTRY05>>32)&0xffff,2)]
tr.append(0xCB0A0129)                 # sub x9,x9,x10  -> slide in x9  (x9=x9-x10)
tr+= [movz(16,TGT&0xffff,0),movk(16,(TGT>>16)&0xffff,1),movk(16,(TGT>>32)&0xffff,2)]
tr.append(0x8B090210)                 # add x16,x16,x9
tr.append(BR16)
trb=b''.join(struct.pack('<I',x) for x in tr)
open('tramp05.bin','wb').write(trb)
print("binds=%d stubs=%d blob@%#x stub=sc48.stub tramp05=%dB entry=%#x TGT=%#x"%(nb,ns,V,len(trb),ENTRY05,TGT))
print("tramp05 hex:",trb.hex())
