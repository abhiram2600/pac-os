// SPDX-License-Identifier: MIT
// Owner replacement of /usr/libexec/init_exclavekit for a board with no exclaves.
//
// launchd runs this as a boot task after the firmware-update early boot services.
// Exclaves are the secure side of Apple's own application processors: there is no
// such thing on this board, and the kernel reports none. The original program then
// has nothing it can do, and launchd ends the boot. This one says so and succeeds.
//
// The kernel shows it over the original with libexec-boot-shim=1.
#include <stdio.h>

int
main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	fprintf(stderr, "init_exclavekit (owner): this board has no exclaves; nothing to start\n");
	return 0;
}
