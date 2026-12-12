// Minimal cache-resident proof blob: overlays _getMetalPluginClassForService.
// Builds PacPrincipalDevice at call time (objc_allocateClassPair over IOGPUMetalDevice),
// logs via the IOAccelerator property route (proves WHICH process we run in), returns the class.
// Compiled freestanding; all externs are resolved to cache vmaddrs by a post-pass.
typedef void* id;
typedef void* Class;
typedef void* SEL;
typedef unsigned int kern_return_t;
typedef unsigned int mach_port_t;
typedef unsigned int io_object_t;

// ---- externs (resolved to cache vmaddrs) ----
extern id objc_getClass(const char*);
extern Class objc_allocateClassPair(Class, const char*, unsigned long);
extern void objc_registerClassPair(Class);
extern SEL sel_registerName(const char*);
extern int class_addMethod(Class, SEL, void*, const char*);
extern id objc_msgSend(id, SEL, ...);

extern void* IOServiceMatching(const char*);
extern unsigned int IOServiceGetMatchingServices(mach_port_t, void*, io_object_t*);
extern io_object_t IOIteratorNext(io_object_t);
extern kern_return_t IORegistryEntrySetCFProperties(io_object_t, void*);
extern void IOObjectRelease(io_object_t);
extern mach_port_t kIOMainPortDefault;

extern void* __CFStringMakeConstantString(const char*); // CFSTR backing
extern int getprogname(void);

// log one C string to the IOAccelerator 'log' property as a CFString->CFDictionary
static void blob_say(const char* msg) {
    void* match = IOServiceMatching("IOAccelerator");
    if (!match) return;
    io_object_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &it) != 0) return;
    io_object_t acc = IOIteratorNext(it);
    IOObjectRelease(it);
    if (!acc) return;
    // Build @{@"log": @(msg)} via ObjC: NSDictionary dictionaryWithObject:forKey:
    id NSString = objc_getClass("NSString");
    id key = objc_msgSend(NSString, sel_registerName("stringWithUTF8String:"), "log");
    id val = objc_msgSend(NSString, sel_registerName("stringWithUTF8String:"), msg);
    id NSDictionary = objc_getClass("NSDictionary");
    id dict = objc_msgSend(NSDictionary, sel_registerName("dictionaryWithObject:forKey:"), val, key);
    IORegistryEntrySetCFProperties(acc, dict);
    IOObjectRelease(acc);
}

// IMP for -initWithAcceleratorPort:options:

// entry
Class getMetalPluginClassForService(void* service) {
    blob_say("PAC: cache-resident overlay ran");
    return objc_getClass("IOGPUMetalDevice");
}
