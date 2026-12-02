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
#include <stdio.h>

int
main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	fprintf(stderr, "watchdogd (owner): no watchdog service on this board; the firmware owns it\n");
	return 0;
}
