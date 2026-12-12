import subprocess, re, sys
DYLD="/Volumes/FizzSeedUpdate26C5035r.arm64eSystemCryptex/System/Library/dyld/dyld_shared_cache_arm64e"
DI="/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/dyld_info"
DYLIBS=["/usr/lib/libobjc.A.dylib",
        "/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation",
        "/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation",
        "/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit",
        "/usr/lib/system/libsystem_c.dylib",
        "/usr/lib/system/libsystem_platform.dylib",
        "/usr/lib/system/libdyld.dylib",
        "/usr/lib/system/libsystem_malloc.dylib",
        "/usr/lib/system/libsystem_blocks.dylib",
        "/usr/lib/libc++.1.dylib"]
def text_base(lib):
    out=subprocess.run([DI,DYLD,lib,"-segments"],capture_output=True,text=True).stdout
    for line in out.splitlines():
        m=re.search(r'(0x[0-9a-fA-F]+)\s+__TEXT\b',line)
        if m: return int(m.group(1),16)
    return None
def exports(lib):
    out=subprocess.run([DI,DYLD,lib,"-exports"],capture_output=True,text=True).stdout
    d={}
    for line in out.splitlines():
        m=re.match(r'\s*(0x[0-9a-fA-F]+)\s+(\S+)',line)
        if m: d[m.group(2)]=int(m.group(1),16)
    return d
want=[s.strip() for s in open(sys.argv[1]).read().split() if s.strip().startswith('_')]
resolved={}; where={}
for lib in DYLIBS:
    tb=text_base(lib)
    if tb is None: 
        print("no __TEXT base for",lib); continue
    ex=exports(lib)
    for s in want:
        if s in resolved: continue
        # exports list symbols with leading underscore as in nm
        if s in ex:
            resolved[s]=tb+ex[s]; where[s]=lib.split('/')[-1]
print("resolved %d / %d"%(len(resolved),len(set(want))))
miss=[s for s in sorted(set(want)) if s not in resolved]
print("MISSING (%d):"%len(miss), miss)
import json
json.dump({s:{"vmaddr":resolved[s],"lib":where[s]} for s in resolved}, open(sys.argv[2],'w'), indent=0)
for s in ("_objc_msgSend","_objc_allocateClassPair","_IOServiceMatching","_IORegistryEntrySetCFProperties","_objc_getClass"):
    if s in resolved: print("  %-34s %#x  %s"%(s,resolved[s],where[s]))
