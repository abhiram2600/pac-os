/* Darwin eventfd shim for Mesa panfrost (pac-os). macOS has no eventfd(2); the
 * only consumer is panfrost_kmod.c (the JM/Midgard backend, UNUSED on Valhall
 * CSF / Mali-G715 which selects panthor). Backed by a pipe so it compiles,
 * links, and behaves sanely if ever called. */
#ifndef _PACOS_SYS_EVENTFD_SHIM_H_
#define _PACOS_SYS_EVENTFD_SHIM_H_
#include <stdint.h>
#if defined(__cplusplus)
extern "C" {
#endif
typedef uint64_t eventfd_t;
#define EFD_CLOEXEC   0
#define EFD_NONBLOCK  0
#define EFD_SEMAPHORE 0
int eventfd(unsigned int initval, int flags);
int eventfd_read(int fd, eventfd_t *value);
int eventfd_write(int fd, eventfd_t value);
#if defined(__cplusplus)
}
#endif
#endif
