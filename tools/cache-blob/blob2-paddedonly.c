typedef void* Class;
extern Class objc_getRequiredClass(const char*);
extern Class objc_allocateClassPair(Class, const char*, unsigned long);
extern void objc_registerClassPair(Class);
// overlay of _getMetalPluginClassForService(service) -> returns the Metal plugin Class.
// Padded-only (BTI-safe): build + register PacPrincipalDevice (subclass of IOGPUMetalDevice), return it.
Class getMetalPluginClassForService(void* service) {
    Class base = objc_getRequiredClass("IOGPUMetalDevice");
    Class c = objc_allocateClassPair(base, "PacPrincipalDevice", 0);
    if (c) { objc_registerClassPair(c); return c; }
    return base;
}
