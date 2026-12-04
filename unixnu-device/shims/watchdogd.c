// SPDX-License-Identifier: MIT
// Owner replacement of /usr/libexec/watchdogd for a board with no watchdog kext.
//
// The real program looks for an IOWatchdog service, which is published by
// Apple's AppleARMWatchdogTimer against their own application processors. This
// board's watchdog belongs to the firmware and the kernel feeds it; there is no
// such service, and finding none the program traps: it dies on SIGTRAP, and
// because its launchd job asks for a panic when it crashes twice in a row, the
// kernel panics and the boot is over.
//
// It does have one way out, which it takes when the machine is a virtual one --
// no watchdog hardware to drive, so nothing to do, so exit cleanly -- and its
// job is set not to restart it after a clean exit. That is the behaviour this
// program has, without telling the rest of the system that it is a guest.
//
// The kernel shows it over the original with libexec-boot-shim=1.
//
// It carries one passenger. Nothing on this board has ever asked Metal for a
// device -- WindowServer will not, having no display it will take, and the
// display needs a renderer, each waiting for the other -- so the plugin in
// /Library/GPUBundles is never looked for. This program runs as root, early,
// before any of that, and asking costs it nothing. The answer cannot be
// printed anywhere this board reads, so it is said through the kernel: the
// accelerator's user client is opened with a type that carries it, and the
// kernel logs the type.
//
//   0x50  Metal returned a device
//   0x51  Metal returned nothing
//   0x52  the frameworks would not load at all
#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>
#include <IOKit/IOKitLib.h>

static void
say(unsigned type)
{
	io_iterator_t found = IO_OBJECT_NULL;
	CFMutableDictionaryRef wanted = IOServiceMatching("IOAccelerator");

	if (wanted == NULL ||
	    IOServiceGetMatchingServices(kIOMainPortDefault, wanted, &found) != KERN_SUCCESS) {
		return;
	}
	for (io_service_t service = IOIteratorNext(found); service != IO_OBJECT_NULL;
	     service = IOIteratorNext(found)) {
		io_connect_t connection = IO_OBJECT_NULL;

		(void)IOServiceOpen(service, mach_task_self(), type, &connection);
		if (connection != IO_OBJECT_NULL) {
			IOServiceClose(connection);
		}
		IOObjectRelease(service);
	}
	IOObjectRelease(found);
}

/*
 * Metal is asked for through dlopen rather than linked, so that this program
 * still runs on a boot where the framework is missing or refuses: a watchdogd
 * that fails to start is a panic, and the question is not worth that.
 */
static void
ask_metal_for_a_device(void)
{
	void *metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_LAZY);

	if (metal == NULL) {
		say(0x52);
		return;
	}
	void *(*create)(void) = (void *(*)(void))dlsym(metal, "MTLCreateSystemDefaultDevice");
	if (create == NULL) {
		say(0x52);
		return;
	}
	say(create() != NULL ? 0x50 : 0x51);
}

int
main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	fprintf(stderr, "watchdogd (owner): no watchdog service on this board; the firmware owns it\n");
	ask_metal_for_a_device();
	return 0;
}
