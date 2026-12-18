/*
 * panfrost_kmod_stub.c -- pac-os Darwin build.
 * The JM/Midgard backend (panfrost_kmod.c) pulls Linux-only fd APIs (eventfd,
 * timerfd, ...) and is never used on Valhall CSF (Mali-G715 -> panthor). We drop
 * it on macOS but pan_kmod.c's backend table still references panfrost_kmod_ops,
 * so provide a stub whose dev_create returns NULL -- pan_kmod_dev_create() then
 * falls through to the panthor backend.
 */
#include "pan_kmod_backend.h"

static struct pan_kmod_dev *
pacos_panfrost_stub_dev_create(int fd, uint32_t flags,
                               const struct pan_kmod_allocator *allocator)
{
   (void)fd; (void)flags; (void)allocator;
   return NULL;   /* never the right backend on stallion; defer to panthor */
}

const struct pan_kmod_ops panfrost_kmod_ops = {
   .dev_create = pacos_panfrost_stub_dev_create,
};
