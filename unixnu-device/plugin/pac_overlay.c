/* Minimal cache-overlay-safe swizzle: no writable globals, no ARC, no NSString.
 * getMetalPluginClassForService -> return the REAL AGXPrincipalDevice with its
 * :options: init swizzled to route to IOGPUMetalDevice's init (which drives the
 * IOGPU). No new class -> no objc-PAC. No static state -> cache-overlay-safe. */
#include <objc/runtime.h>
#include <objc/message.h>

struct pac_super { id receiver; Class super_class; };

static id pac_init(id self, SEL _cmd, unsigned int port, id opts)
{
	struct pac_super up = { self, objc_getClass("IOGPUMetalDevice") };
	id (*send)(struct pac_super *, SEL, unsigned int, id) =
		(id (*)(struct pac_super *, SEL, unsigned int, id))objc_msgSendSuper;
	return send(&up, _cmd, port, opts);
}

Class pac_get_metal_plugin_class(void *service);
Class pac_get_metal_plugin_class(void *service)
{
	(void)service;
	Class c = objc_getClass("AGXPrincipalDevice");
	if (c == (Class)0) {
		return (Class)0;
	}
	class_replaceMethod(c, sel_registerName("initWithAcceleratorPort:options:"),
	                    (IMP)pac_init, "@@:I@");
	return c;
}
